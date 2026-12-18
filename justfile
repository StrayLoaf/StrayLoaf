# StrayLoaf 的开发期任务入口。菜谱名与 gloves 子命令无关，只服务本仓库的日常检查。
set shell := ["bash", "-euo", "pipefail", "-c"]

# 与 CI 相同的全量检查
check: lint typecheck shellcheck test

# ruff 静态检查
lint:
    uv run ruff check .

# pyright 类型检查，配置见 pyproject.toml
# pyright 需要联网下载 Node 运行时，这与用例里的网络开关无关
typecheck:
    uv run pyright

# shell 脚本检查：宿主脚本按 bash，设备侧脚本按 mksh（ksh 同族）
shellcheck:
    shellcheck -x gloves/sandbox.sh
    shellcheck -s ksh recipe/*/*/shared/vendor/*.sh
    find recipe -type f -name '*.sh' -not -path '*/shared/vendor/*' \
        -not -path '*/shared/hals/camera/libcamera/*' -exec shellcheck -x {} +

# 补丁层次计数：标准化度量，发布档判定加 --profile release
kinds *args:
    uv run python tools/host/patch-kinds.py {{args}}

# ruff 格式化
fmt:
    uv run ruff format .

# 单元与集成用例，缺宿主机组件的用例自行跳过
test:
    uv run pytest

# 需要网络的端到端用例（装包与真实仓库）
test-network:
    STRAYLOAF_NETWORK=1 uv run pytest

# 视频解码探针：先编 ffmpeg 静态库，再打 APK（参数透传给 build.sh，如 --install）
video-probe *args:
    cd tools/video-probe && ./ffmpeg/build.sh && ./build.sh {{args}}
