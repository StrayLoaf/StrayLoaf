set shell := ["bash", "-euo", "pipefail", "-c"]

check: lint typecheck shellcheck test

lint:
    uv run ruff check .

typecheck:
    uv run pyright

shellcheck:
    shellcheck -x gloves/sandbox.sh
    shellcheck -s ksh recipe/*/*/vendor/*.sh
    find recipe -type f -name '*.sh' \( -path '*/modules/*/files/*' -o -path '*/ACK/*/files/*' -o -path '*/Linux/*/files/*' -o -path '*/hal/*/files/*' -o -path '*/service/*/files/*' \) \
        -exec shellcheck -s ksh {} +
    find recipe -type f -name '*.sh' -not -path '*/vendor/*' \
        -not -path '*/modules/*/files/*' -not -path '*/ACK/*/files/*' -not -path '*/Linux/*/files/*' \
        -not -path '*/hal/*/files/*' -not -path '*/service/*/files/*' \
        -not -path '*/hal/camera/src/libcamera/*' -exec shellcheck -x {} +

kinds *args:
    uv run python tools/host/patch-kinds.py {{args}}

fmt:
    uv run ruff format .

test:
    uv run pytest

test-network:
    STRAYLOAF_NETWORK=1 uv run pytest

video-probe *args:
    cd tools/video-probe && ./ffmpeg/build.sh && ./build.sh {{args}}
