# SPDX-License-Identifier: GPL-3.0-or-later
"""下载：超时、失败提示与半截文件清理。"""

from __future__ import annotations

import socket
import threading
import time

import pytest

from gloves import download
from gloves.errors import GlovesError
from gloves.ui import Ui


class SilentServer:
    """接受连接后不回任何数据，让客户端停在等待响应头上。"""

    def __init__(self) -> None:
        self.socket = socket.socket()
        self.socket.bind(("127.0.0.1", 0))
        self.socket.listen(1)
        self.port = self.socket.getsockname()[1]
        self.thread = threading.Thread(target=self._hold, daemon=True)

    def __enter__(self) -> SilentServer:
        self.thread.start()
        return self

    def __exit__(self, *_exc: object) -> None:
        self.socket.close()

    def _hold(self) -> None:
        try:
            connection, _ = self.socket.accept()
        except OSError:
            return
        try:
            # 覆盖客户端超时的时刻，随后关闭
            time.sleep(2)
        finally:
            connection.close()


class TruncatingServer:
    """声明长度大于实际发送量，模拟连接在传完之前断开。"""

    def __init__(self, declared: int, body: bytes) -> None:
        self.socket = socket.socket()
        self.socket.bind(("127.0.0.1", 0))
        self.socket.listen(1)
        self.port = self.socket.getsockname()[1]
        self.declared = declared
        self.body = body
        self.thread = threading.Thread(target=self._serve, daemon=True)

    def __enter__(self) -> TruncatingServer:
        self.thread.start()
        return self

    def __exit__(self, *_exc: object) -> None:
        self.socket.close()

    def _serve(self) -> None:
        try:
            connection, _ = self.socket.accept()
        except OSError:
            return
        with connection:
            connection.recv(4096)
            head = (
                b"HTTP/1.1 200 OK\r\n"
                b"Content-Type: application/octet-stream\r\n"
                b"Content-Length: " + str(self.declared).encode() + b"\r\n\r\n"
            )
            connection.sendall(head + self.body)


@pytest.fixture
def urllib_only(monkeypatch: pytest.MonkeyPatch) -> None:
    """固定使用 urllib 分支。"""
    monkeypatch.setattr(download, "ARIA2", "aria2c-not-installed-in-test")


def test_下载超时终止并清理半截文件(
    tmp_path, monkeypatch: pytest.MonkeyPatch, urllib_only: None
) -> None:
    monkeypatch.setenv(download.TIMEOUT_ENV, "1")
    target = tmp_path / "payload.bin"
    with SilentServer() as server, pytest.raises(GlovesError) as info:
        download.fetch(f"http://127.0.0.1:{server.port}/payload.bin", target, Ui(), "probe")
    assert "超时" in str(info.value)
    assert not target.exists()


def test_连接提前断开时按不完整终止并清理(tmp_path, urllib_only: None) -> None:
    target = tmp_path / "payload.bin"
    with (
        TruncatingServer(declared=100, body=b"0123456789") as server,
        pytest.raises(GlovesError) as info,
    ):
        download.fetch(f"http://127.0.0.1:{server.port}/payload.bin", target, Ui(), "probe")
    assert "不完整" in str(info.value)
    assert not target.exists()


def test_连接失败时给出提示(tmp_path, urllib_only: None) -> None:
    # 挑一个刚释放的端口，连上去会被拒绝
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    target = tmp_path / "payload.bin"
    with pytest.raises(GlovesError) as info:
        download.fetch(f"http://127.0.0.1:{port}/payload.bin", target, Ui(), "probe")
    assert "下载失败" in str(info.value)
    assert not target.exists()


@pytest.mark.parametrize("raw", ["0", "-5", "abc", "1.5"])
def test_超时数值非法时终止(tmp_path, monkeypatch: pytest.MonkeyPatch, raw: str) -> None:
    monkeypatch.setenv(download.TIMEOUT_ENV, raw)
    with pytest.raises(GlovesError) as info:
        download.timeout()
    assert download.TIMEOUT_ENV in str(info.value)


def test_超时缺省与数值(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(download.TIMEOUT_ENV, raising=False)
    assert download.timeout() == download.DEFAULT_TIMEOUT
    monkeypatch.setenv(download.TIMEOUT_ENV, "7")
    assert download.timeout() == 7
