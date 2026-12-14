# SPDX-License-Identifier: GPL-3.0-or-later
"""进度显示：单位换算、非终端里程碑输出与终态摘要。"""

from __future__ import annotations

import time
from pathlib import Path

from support import require

from gloves.progress import Progress, human_duration, human_size
from gloves.ui import Ui


def test_单位换算() -> None:
    assert human_size(0) == "0 B"
    assert human_size(1023) == "1023 B"
    assert human_size(1024) == "1.0 KiB"
    assert human_size(1536) == "1.5 KiB"
    assert human_size(3 * (1 << 30)) == "3.0 GiB"


def test_时长换算() -> None:
    assert human_duration(9) == "00:09"
    assert human_duration(75) == "01:15"
    assert human_duration(3672) == "1:01:12"


def test_非终端按里程碑输出(capsys) -> None:
    ui = Ui(color="never")
    progress = Progress(ui, "ingredient/kernel", total=100)
    for done in range(0, 101, 5):
        progress.update(done)
    progress.finish(note="完成", done=100)
    out = capsys.readouterr().out
    assert "ingredient/kernel" in out
    assert "100%" in out
    assert "用时" in out
    # 里程碑输出避开每 5% 一行的密度，最多 11 行加终态
    assert len(out.strip().splitlines()) <= 12


def test_静默模式不输出(capsys) -> None:
    ui = Ui(color="never", quiet=True)
    progress = Progress(ui, "x", total=10)
    progress.update(5)
    progress.finish(done=10)
    assert capsys.readouterr().out == ""


def test_缺少总量时按时间输出(capsys) -> None:
    ui = Ui(color="never")
    progress = Progress(ui, "git", total=None)
    progress.update(1234)
    # 首次 update 即触发 0 号里程碑
    assert "git" in capsys.readouterr().out
    progress.update(5678)
    progress.finish(done=5678)
    assert "用时" in capsys.readouterr().out


def test_本地文件经_urllib(tmp_path: Path, capsys) -> None:
    from gloves import download

    source = tmp_path / "payload.bin"
    source.write_bytes(b"x" * (2 << 20))
    destination = tmp_path / "out" / "payload.bin"
    ui = Ui(color="never")
    size = download.fetch(f"file://{source}", destination, ui, "payload")
    assert size == source.stat().st_size
    assert destination.read_bytes() == source.read_bytes()
    assert "用时" in capsys.readouterr().out


def test_http_经_aria2(tmp_path: Path, capsys) -> None:
    require("aria2c")
    import http.server
    import threading

    from gloves import download

    serve_dir = tmp_path / "serve"
    serve_dir.mkdir()
    (serve_dir / "pkg.bin").write_bytes(b"y" * (3 << 20))

    handler = lambda *args, **kwargs: http.server.SimpleHTTPRequestHandler(  # noqa: E731
        *args, directory=str(serve_dir), **kwargs
    )
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        port = server.server_address[1]
        destination = tmp_path / "out" / "pkg.bin"
        ui = Ui(color="never", verbose=True)
        size = download.fetch(f"http://127.0.0.1:{port}/pkg.bin", destination, ui, "pkg")
    finally:
        server.shutdown()
        thread.join(timeout=5)

    assert size == 3 << 20
    captured = capsys.readouterr().out
    assert "aria2c" in captured
    assert destination.read_bytes()[:4] == b"yyyy"
    time.sleep(0)
