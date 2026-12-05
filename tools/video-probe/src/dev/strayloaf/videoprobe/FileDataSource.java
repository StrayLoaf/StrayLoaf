// SPDX-License-Identifier: GPL-3.0-or-later
package dev.strayloaf.videoprobe;

import android.content.ContentResolver;
import android.content.res.AssetFileDescriptor;
import android.media.MediaDataSource;
import android.net.Uri;

import java.io.FileInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;

/**
 * 把文件读成 MediaDataSource，让 MediaExtractor 走进程内解封装。
 *
 * 直接给路径或文件描述符时解封装发生在 media.extractor 服务里，样本经 binder 拷回；
 * 这条路在部分 GSI 上会让 libstagefright 的 MediaBuffer::set_range 断言、整个进程
 * 以 SIGABRT 终止。
 */
final class FileDataSource extends MediaDataSource {

    private final AssetFileDescriptor descriptor;
    private final FileInputStream stream;
    private final FileChannel channel;
    private final long baseOffset;
    private final long length;

    private FileDataSource(AssetFileDescriptor descriptor, FileInputStream stream,
                           FileChannel channel, long baseOffset, long length) {
        this.descriptor = descriptor;
        this.stream = stream;
        this.channel = channel;
        this.baseOffset = baseOffset;
        this.length = length;
    }

    static FileDataSource open(ContentResolver resolver, Uri uri) throws IOException {
        if ("file".equals(uri.getScheme())) {
            FileInputStream stream = new FileInputStream(uri.getPath());
            FileChannel channel = stream.getChannel();
            return new FileDataSource(null, stream, channel, 0, channel.size());
        }
        AssetFileDescriptor descriptor = resolver.openAssetFileDescriptor(uri, "r");
        if (descriptor == null) {
            throw new IOException("无法打开 " + uri);
        }
        FileInputStream stream = new FileInputStream(descriptor.getFileDescriptor());
        FileChannel channel = stream.getChannel();
        long length = descriptor.getLength();
        if (length < 0) {
            length = channel.size() - descriptor.getStartOffset();
        }
        return new FileDataSource(descriptor, stream, channel, descriptor.getStartOffset(), length);
    }

    @Override
    public int readAt(long position, byte[] buffer, int offset, int size) throws IOException {
        if (position >= length) {
            return -1;
        }
        int want = (int) Math.min(size, length - position);
        ByteBuffer target = ByteBuffer.wrap(buffer, offset, want);
        return channel.read(target, baseOffset + position);
    }

    @Override
    public long getSize() {
        return length;
    }

    @Override
    public void close() throws IOException {
        stream.close();
        if (descriptor != null) {
            descriptor.close();
        }
    }
}
