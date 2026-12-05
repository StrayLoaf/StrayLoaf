// SPDX-License-Identifier: GPL-3.0-or-later
/* 软解路径：libavformat 解封装、libavcodec 解码、libswscale 转 RGBA 后贴上 Surface；
 * 定速按 PTS 在 native 侧做，规则与硬解一致。 */
#include <jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define TAG "VideoProbeSoft"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/** Java 侧 SoftPlayback.Sink 的方法句柄，会话开始时解析一次。 */
typedef struct {
    jobject sink;
    jmethodID onStreamInfo;
    jmethodID onInfo;
    jmethodID onFrame;
    jmethodID shouldStop;
    jmethodID isPaused;
    jmethodID takeSeekUs;
    jmethodID takeStep;
} sink_t;

static void info(JNIEnv *env, sink_t *sink, const char *fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    LOGI("%s", text);
    jstring message = (*env)->NewStringUTF(env, text);
    if (message != NULL) {
        (*env)->CallVoidMethod(env, sink->sink, sink->onInfo, message);
        (*env)->DeleteLocalRef(env, message);
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
}

static int call_should_stop(JNIEnv *env, sink_t *sink) {
    jboolean stop = (*env)->CallBooleanMethod(env, sink->sink, sink->shouldStop);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return 1;
    }
    return stop;
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_ns(int64_t ns) {
    if (ns <= 0) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = ns / 1000000000LL;
    ts.tv_nsec = ns % 1000000000LL;
    nanosleep(&ts, NULL);
}

static double present(AVFrame *frame, struct SwsContext **sws, ANativeWindow *window,
                      int width, int height) {
    if (*sws == NULL) {
        *sws = sws_getContext(frame->width, frame->height, (enum AVPixelFormat) frame->format,
                              width, height, AV_PIX_FMT_RGBA,
                              SWS_BILINEAR, NULL, NULL, NULL);
        if (*sws == NULL) {
            return -1;
        }
    }
    int64_t start = now_ns();
    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(window, &buffer, NULL) != 0) {
        return -1;
    }
    uint8_t *dstData[4] = {(uint8_t *) buffer.bits, NULL, NULL, NULL};
    int dstLinesize[4] = {buffer.stride * 4, 0, 0, 0};
    sws_scale(*sws, (const uint8_t *const *) frame->data, frame->linesize, 0, frame->height,
              dstData, dstLinesize);
    ANativeWindow_unlockAndPost(window);
    return (now_ns() - start) / 1e6;
}

JNIEXPORT jstring JNICALL
Java_dev_strayloaf_videoprobe_SoftDecoder_version(JNIEnv *env, jclass clazz) {
    (void) clazz;
    return (*env)->NewStringUTF(env, av_version_info());
}

JNIEXPORT jint JNICALL
Java_dev_strayloaf_videoprobe_SoftDecoder_run(JNIEnv *env, jclass clazz, jstring path,
                                              jobject surface, jobject sinkObject,
                                              jfloat speed, jboolean loop) {
    (void) clazz;
    sink_t sink;
    memset(&sink, 0, sizeof(sink));

    jclass sinkClass = (*env)->GetObjectClass(env, sinkObject);
    sink.sink = (*env)->NewGlobalRef(env, sinkObject);
    sink.onStreamInfo = (*env)->GetMethodID(env, sinkClass, "onStreamInfo",
                                            "(IIJFLjava/lang/String;)V");
    sink.onInfo = (*env)->GetMethodID(env, sinkClass, "onInfo", "(Ljava/lang/String;)V");
    sink.onFrame = (*env)->GetMethodID(env, sinkClass, "onFrame", "(JDDJJJ)V");
    sink.shouldStop = (*env)->GetMethodID(env, sinkClass, "shouldStop", "()Z");
    sink.isPaused = (*env)->GetMethodID(env, sinkClass, "isPaused", "()Z");
    sink.takeSeekUs = (*env)->GetMethodID(env, sinkClass, "takeSeekUs", "()J");
    sink.takeStep = (*env)->GetMethodID(env, sinkClass, "takeStep", "()Z");
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteGlobalRef(env, sink.sink);
        return -1;
    }

    const char *cpath = (*env)->GetStringUTFChars(env, path, NULL);
    if (cpath == NULL) {
        (*env)->DeleteGlobalRef(env, sink.sink);
        return -1;
    }

    int rc = 0;
    AVFormatContext *format = NULL;
    AVCodecContext *codec = NULL;
    AVPacket *packet = NULL;
    AVFrame *frame = NULL;
    struct SwsContext *sws = NULL;
    ANativeWindow *window = NULL;

    info(env, &sink, "软解 ffmpeg %s，来源 %s", av_version_info(), cpath);

    if (avformat_open_input(&format, cpath, NULL, NULL) < 0) {
        info(env, &sink, "解封装失败：avformat_open_input");
        rc = -2;
        goto done;
    }
    if (avformat_find_stream_info(format, NULL) < 0) {
        info(env, &sink, "解封装失败：avformat_find_stream_info");
        rc = -2;
        goto done;
    }

    const AVCodec *decoder = NULL;
    int stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (stream < 0 || decoder == NULL) {
        info(env, &sink, "没有可解的视频轨道");
        rc = -2;
        goto done;
    }
    AVStream *video = format->streams[stream];
    for (unsigned i = 0; i < format->nb_streams; i++) {
        AVStream *other = format->streams[i];
        const char *kind = av_get_media_type_string(other->codecpar->codec_type);
        const AVCodecDescriptor *descriptor = avcodec_descriptor_get(other->codecpar->codec_id);
        info(env, &sink, "轨道 #%u %s %s %dx%d", i, kind ? kind : "?",
             descriptor ? descriptor->name : "?",
             other->codecpar->width, other->codecpar->height);
    }

    codec = avcodec_alloc_context3(decoder);
    if (codec == NULL || avcodec_parameters_to_context(codec, video->codecpar) < 0) {
        info(env, &sink, "无法建立解码上下文");
        rc = -2;
        goto done;
    }
    // 软解要靠多线程才跟得上 1080p；帧级线程不改变输出顺序，读数含义与硬解一致
    codec->thread_count = 4;
    codec->thread_type = FF_THREAD_FRAME;
    if (avcodec_open2(codec, decoder, NULL) < 0) {
        info(env, &sink, "解码器打开失败：%s", decoder->name);
        rc = -2;
        goto done;
    }

    double durationUs = format->duration != AV_NOPTS_VALUE ? (double) format->duration : 0;
    double frameRate = av_q2d(video->avg_frame_rate);
    if (frameRate <= 0) {
        frameRate = av_q2d(video->r_frame_rate);
    }
    info(env, &sink, "解码器 %s（libavcodec，CPU 4 线程）%dx%d %s", decoder->name,
         codec->width, codec->height, av_get_pix_fmt_name(codec->pix_fmt));
    (*env)->CallVoidMethod(env, sink.sink, sink.onStreamInfo, codec->width, codec->height,
                           (jlong) llround(durationUs), (jfloat) frameRate,
                           (*env)->NewStringUTF(env, decoder->name));

    window = ANativeWindow_fromSurface(env, surface);
    if (window == NULL) {
        info(env, &sink, "拿不到 Surface 的 native window");
        rc = -2;
        goto done;
    }
    ANativeWindow_setBuffersGeometry(window, codec->width, codec->height,
                                     WINDOW_FORMAT_RGBA_8888);

    packet = av_packet_alloc();
    frame = av_frame_alloc();

    int64_t ptsBaseUs = -1;
    int64_t paceBaseNs = 0;
    int64_t lastPtsUs = 0;
    long long packets = 0;
    long long bytes = 0;
    long long frames = 0;
    long long keyFrames = 0;
    int eos = 0;
    int finished = 0;
    double speedFactor = speed > 0 ? speed : 1.0;
    int64_t stepStart = now_ns();

    while (!call_should_stop(env, &sink)) {
        jlong seekUs = (*env)->CallLongMethod(env, sink.sink, sink.takeSeekUs);
        if (seekUs >= 0) {
            int64_t target = av_rescale(seekUs, AV_TIME_BASE, 1000000);
            if (av_seek_frame(format, stream, target, AVSEEK_FLAG_BACKWARD) < 0) {
                info(env, &sink, "跳转失败：%lld ms", (long long) (seekUs / 1000));
            } else {
                info(env, &sink, "跳转到 %lld ms（av_seek_frame + flush）",
                     (long long) (seekUs / 1000));
            }
            avcodec_flush_buffers(codec);
            ptsBaseUs = -1;
            eos = 0;
            finished = 0;
        }

        int paused = (*env)->CallBooleanMethod(env, sink.sink, sink.isPaused);
        int step = 0;
        if (paused) {
            step = (*env)->CallBooleanMethod(env, sink.sink, sink.takeStep);
            if (!step) {
                sleep_ns(10 * 1000000LL);
                continue;
            }
        }

        if (!eos) {
            stepStart = now_ns();
            int err = av_read_frame(format, packet);
            if (err < 0) {
                avcodec_send_packet(codec, NULL);
                eos = 1;
                info(env, &sink, "输入结束：已送 flush 包，收尾帧");
            } else {
                if (packet->stream_index == stream) {
                    avcodec_send_packet(codec, packet);
                    packets++;
                    bytes += packet->size;
                }
                av_packet_unref(packet);
            }
        }

        for (;;) {
            int err = avcodec_receive_frame(codec, frame);
            if (err == AVERROR(EAGAIN)) {
                break;
            }
            if (err == AVERROR_EOF) {
                finished = 1;
                break;
            }
            if (err < 0) {
                info(env, &sink, "解码失败：%d", err);
                rc = -2;
                goto done;
            }
            // 帧级多线程下解码耗时落在 send_packet 里，按读包到取到帧整段计
            double decodeMs = (now_ns() - stepStart) / 1e6;
            if (frame->key_frame) {
                keyFrames++;
            }

            int64_t ptsUs = frame->best_effort_timestamp != AV_NOPTS_VALUE
                            ? frame->best_effort_timestamp : frame->pts;
            if (ptsUs != AV_NOPTS_VALUE) {
                ptsUs = av_rescale_q(ptsUs, video->time_base, AV_TIME_BASE_Q);
                lastPtsUs = ptsUs;
            } else {
                ptsUs = lastPtsUs;
            }

            if (ptsBaseUs < 0) {
                ptsBaseUs = ptsUs;
                paceBaseNs = now_ns();
            }
            int64_t target = paceBaseNs +
                             (int64_t) ((double) (ptsUs - ptsBaseUs) * 1000.0 / speedFactor);
            while (!call_should_stop(env, &sink)) {
                int64_t remaining = target - now_ns();
                if (remaining <= 0) {
                    break;
                }
                sleep_ns(remaining > 5000000LL ? 5000000LL : remaining);
            }
            double scaleMs = present(frame, &sws, window, codec->width, codec->height);
            if (scaleMs < 0) {
                info(env, &sink, "贴图失败：ANativeWindow_lock 或 sws_getContext");
                rc = -2;
                goto done;
            }
            (*env)->CallVoidMethod(env, sink.sink, sink.onFrame, (jlong) ptsUs,
                                   (jdouble) decodeMs, (jdouble) scaleMs,
                                   (jlong) packets, (jlong) bytes, (jlong) keyFrames);
            frames++;
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
            }
            if (paused && step) {
                break;
            }
            // 同一轮里可能取出多帧，第二帧之后按实际间隔再计
            stepStart = now_ns();
        }

        if (finished) {
            if (!loop) {
                break;
            }
            av_seek_frame(format, stream, 0, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(codec);
            ptsBaseUs = -1;
            eos = 0;
            finished = 0;
            info(env, &sink, "循环：回到起点");
        }
    }

    info(env, &sink, "软解会话结束：解出 %lld 帧，送入 %lld 片，%lld 字节",
         frames, packets, bytes);

done:
    if (frame != NULL) {
        av_frame_free(&frame);
    }
    if (packet != NULL) {
        av_packet_free(&packet);
    }
    if (sws != NULL) {
        sws_freeContext(sws);
    }
    if (window != NULL) {
        ANativeWindow_release(window);
    }
    if (codec != NULL) {
        avcodec_free_context(&codec);
    }
    if (format != NULL) {
        avformat_close_input(&format);
    }
    (*env)->ReleaseStringUTFChars(env, path, cpath);
    (*env)->DeleteGlobalRef(env, sink.sink);
    return rc;
}
