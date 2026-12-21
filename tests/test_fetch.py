# SPDX-License-Identifier: GPL-3.0-or-later
"""fetch：git 与 tarball 同步、pantry 解出文件、未接入来源的终止行为。"""

from __future__ import annotations

import hashlib
import io
import shutil
import subprocess
import tarfile
import zipfile
from pathlib import Path

from support import require

from gloves.cli import main
from gloves.commands.fetch import GIT_LOW_SPEED_LIMIT, _git_network_argv

GIT_ENV = ["-c", "user.name=fetch-test", "-c", "user.email=fetch-test@local"]


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def make_repo(root: Path, name: str = "upstream") -> Path:
    require("git")
    repo = root / "repos" / name
    repo.mkdir(parents=True)
    subprocess.run(["git", "init", "--quiet", "-b", "main", str(repo)], check=True)
    write(repo, "version.txt", "v1\n")
    subprocess.run(["git", "-C", str(repo), *GIT_ENV, "add", "-A"], check=True)
    subprocess.run(["git", "-C", str(repo), *GIT_ENV, "commit", "--quiet", "-m", "v1"], check=True)
    subprocess.run(["git", "-C", str(repo), "tag", "v1"], check=True)
    return repo


def recipe(root: Path, body: str) -> None:
    write(
        root,
        "recipe/demo/mainline/recipe.yaml",
        f"schema: 1\ndevice: demo\nsystem: mainline\n{body}",
    )


def fetch(root: Path, *extra: str) -> int:
    require("cp")
    return main(["-r", str(root), "--color", "never", "fetch", "demo/mainline", *extra])


def test_git_来源按_tag_检出(tmp_path: Path) -> None:
    repo = make_repo(tmp_path)
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      url: file://{repo}
      ref: v1
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "ingredient/kernel/1.0/version.txt").read_text(encoding="utf-8") == "v1\n"
    assert (tmp_path / "ingredient/kernel/1.0/.git").is_dir()


def test_已检出的_git_不重复克隆(tmp_path: Path, capsys) -> None:
    repo = make_repo(tmp_path)
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      url: file://{repo}
      ref: v1
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    capsys.readouterr()
    assert fetch(tmp_path) == 0
    assert "就绪" in capsys.readouterr().out


def test_新_tag_时切换检出(tmp_path: Path) -> None:
    repo = make_repo(tmp_path)
    body = f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      url: file://{repo}
      ref: v1
  pantry: []
"""
    recipe(tmp_path, body)
    assert fetch(tmp_path) == 0

    write(repo, "version.txt", "v2\n")
    subprocess.run(["git", "-C", str(repo), *GIT_ENV, "commit", "--quiet", "-am", "v2"], check=True)
    subprocess.run(["git", "-C", str(repo), "tag", "v2"], check=True)

    recipe(tmp_path, body.replace("ref: v1", "ref: v2"))
    assert fetch(tmp_path) == 0
    assert (tmp_path / "ingredient/kernel/1.0/version.txt").read_text(encoding="utf-8") == "v2\n"


def test_多版本_ingredient_共存(tmp_path: Path) -> None:
    repo = make_repo(tmp_path)
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      url: file://{repo}
      ref: v1
    uboot:
      version: "2.0"
      source: git
      url: file://{repo}
      ref: v1
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "ingredient/kernel/1.0/version.txt").is_file()
    assert (tmp_path / "ingredient/uboot/2.0/version.txt").is_file()


def make_repo_with_submodule(root: Path) -> Path:
    """上游仓库带一个子模组。

    子模组地址用相对路径：``file://`` 的子模组会被 git 的协议白名单拦下，本地路径不受限。
    """
    repo = make_repo(root)
    sub = root / "repos" / "sub"
    sub.mkdir(parents=True)
    subprocess.run(["git", "init", "--quiet", "-b", "main", str(sub)], check=True)
    write(sub, "sub.txt", "from submodule\n")
    subprocess.run(["git", "-C", str(sub), *GIT_ENV, "add", "-A"], check=True)
    subprocess.run(["git", "-C", str(sub), *GIT_ENV, "commit", "--quiet", "-m", "sub"], check=True)

    subprocess.run(
        [
            "git",
            "-C",
            str(repo),
            "-c",
            "protocol.file.allow=always",
            *GIT_ENV,
            "submodule",
            "add",
            "--quiet",
            "../sub",
            "deps/sub",
        ],
        check=True,
    )
    subprocess.run(
        ["git", "-C", str(repo), *GIT_ENV, "commit", "--quiet", "-am", "sub"], check=True
    )
    subprocess.run(["git", "-C", str(repo), "tag", "-f", "v1"], check=True)
    return repo


def test_git_来源带子模组时一并检出(tmp_path: Path, capsys, monkeypatch) -> None:
    """submodules 为真时递归初始化，已就位的树不再重复拉取。"""
    monkeypatch.setenv("GIT_ALLOW_PROTOCOL", "file")
    repo = make_repo_with_submodule(tmp_path)
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      url: {repo}
      ref: v1
      submodules: true
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    sub = tmp_path / "ingredient/kernel/1.0/deps/sub/sub.txt"
    assert sub.read_text(encoding="utf-8") == "from submodule\n"

    capsys.readouterr()
    assert fetch(tmp_path) == 0
    out = capsys.readouterr().out
    assert "就绪" in out
    assert "子模组已补齐" not in out


def test_已检出的_git_缺子模组时补齐(tmp_path: Path, capsys, monkeypatch) -> None:
    """HEAD 没变但子模组目录缺失时仍然补齐：中断过一轮或配方新近才声明 submodules。"""
    monkeypatch.setenv("GIT_ALLOW_PROTOCOL", "file")
    repo = make_repo_with_submodule(tmp_path)
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      url: {repo}
      ref: v1
      submodules: true
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    shutil.rmtree(tmp_path / "ingredient/kernel/1.0/deps")
    capsys.readouterr()

    assert fetch(tmp_path) == 0
    assert "子模组已补齐" in capsys.readouterr().out
    assert (tmp_path / "ingredient/kernel/1.0/deps/sub/sub.txt").is_file()


def test_submodules_只用于_git_来源(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        """hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: tarball
      url: file:///nonexistent.tar.gz
      submodules: true
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "submodules 只适用于 git 来源" in capsys.readouterr().err


def test_submodules_须为布尔值(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        """hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      url: file:///nonexistent
      ref: v1
      submodules: "yes"
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "submodules 须为布尔值" in capsys.readouterr().err


def test_tarball_来源下载校验并解包(tmp_path: Path) -> None:
    source = tmp_path / "repos" / "pkg-1.0"
    write(source, "version.txt", "tarball\n")
    archive = tmp_path / "repos" / "pkg-1.0.tar.gz"
    with tarfile.open(archive, "w:gz") as bundle:
        bundle.add(source, arcname="pkg-1.0")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    text = (tmp_path / "ingredient/uboot/1.0/version.txt").read_text(encoding="utf-8")
    assert text == "tarball\n"


def test_tarball_解压_zstd_归档(tmp_path: Path) -> None:
    """tarfile 原生支持 zstd，确认 tarball 来源可以直接给出 .tar.zst。"""
    require("zstd")
    source = tmp_path / "repos" / "pkg-1.0"
    write(source, "version.txt", "zstd\n")
    plain = tmp_path / "repos" / "pkg-1.0.tar"
    with tarfile.open(plain, "w") as bundle:
        bundle.add(source, arcname="pkg-1.0")
    archive = tmp_path / "repos" / "pkg-1.0.tar.zst"
    subprocess.run(["zstd", "-q", "-f", "-o", str(archive), str(plain)], check=True)
    plain.unlink()
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    text = (tmp_path / "ingredient/uboot/1.0/version.txt").read_text(encoding="utf-8")
    assert text == "zstd\n"


def test_tarball_缓存命中点号版版本号(tmp_path: Path) -> None:
    source = tmp_path / "repos" / "pkg-1.0.2"
    write(source, "version.txt", "cached\n")
    archive = tmp_path / "repos" / "pkg-1.0.2.tar.gz"
    with tarfile.open(archive, "w:gz") as bundle:
        bundle.add(source, arcname="pkg-1.0.2")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    cache = tmp_path / "ingredient" / ".cache"
    cache.mkdir(parents=True)
    cached = cache / f"{digest}.tar.gz"
    cached.write_bytes(archive.read_bytes())
    archive.unlink()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0.2"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    text = (tmp_path / "ingredient/uboot/1.0.2/version.txt").read_text(encoding="utf-8")
    assert text == "cached\n"


def test_tarball_保留绝对路径符号链接(tmp_path: Path) -> None:
    """发行版 rootfs 归档里有 /etc/resolv.conf 这种指向绝对路径的链接，解包时原样保留。"""
    archive = tmp_path / "repos" / "pkg-1.0.tar.gz"
    archive.parent.mkdir(parents=True)
    with tarfile.open(archive, "w:gz") as bundle:
        directory = tarfile.TarInfo("pkg-1.0/etc")
        directory.type = tarfile.DIRTYPE
        directory.mode = 0o755
        bundle.addfile(directory)
        link = tarfile.TarInfo("pkg-1.0/etc/resolv.conf")
        link.type = tarfile.SYMTYPE
        link.linkname = "/run/systemd/resolve/stub-resolv.conf"
        bundle.addfile(link)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    link = tmp_path / "ingredient/uboot/1.0/etc/resolv.conf"
    assert link.is_symlink()
    assert link.readlink() == Path("/run/systemd/resolve/stub-resolv.conf")


def test_tarball_强制同步删除只读目录(tmp_path: Path) -> None:
    """归档里有 0555 目录：删除其中子项需要父目录可写，强制同步时先补权限再删。"""
    archive = tmp_path / "repos" / "pkg-1.0.tar.gz"
    archive.parent.mkdir(parents=True)
    with tarfile.open(archive, "w:gz") as bundle:
        directory = tarfile.TarInfo("pkg-1.0/anchors")
        directory.type = tarfile.DIRTYPE
        directory.mode = 0o555
        bundle.addfile(directory)
        certificate = tarfile.TarInfo("pkg-1.0/anchors/demo.pem")
        certificate.size = 0
        certificate.mode = 0o444
        bundle.addfile(certificate)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    assert fetch(tmp_path, "--force") == 0
    assert (tmp_path / "ingredient/uboot/1.0/anchors/demo.pem").is_file()


def test_tarball_残留暂存目录时重新解包(tmp_path: Path) -> None:
    """上次解包中途退出时，目标目录可能只有半棵树；暂存目录还在就不算就绪。"""
    source = tmp_path / "repos" / "pkg-1.0"
    write(source, "version.txt", "tarball\n")
    archive = tmp_path / "repos" / "pkg-1.0.tar.gz"
    with tarfile.open(archive, "w:gz") as bundle:
        bundle.add(source, arcname="pkg-1.0")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    (tmp_path / "ingredient/uboot/1.0/version.txt").unlink()
    staging = tmp_path / "ingredient/.unpack-ingredient-uboot-1.0"
    write(staging, "version.txt", "half\n")
    assert fetch(tmp_path) == 0
    assert (tmp_path / "ingredient/uboot/1.0/version.txt").read_text(encoding="utf-8") == (
        "tarball\n"
    )
    assert not staging.exists()


def test_tarball_用_hash_字段校验任意算法(tmp_path: Path) -> None:
    source = tmp_path / "repos" / "pkg-1.0"
    write(source, "version.txt", "tarball\n")
    archive = tmp_path / "repos" / "pkg-1.0.tar.gz"
    with tarfile.open(archive, "w:gz") as bundle:
        bundle.add(source, arcname="pkg-1.0")
    digest = hashlib.md5(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      hash: md5:{digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    text = (tmp_path / "ingredient/uboot/1.0/version.txt").read_text(encoding="utf-8")
    assert text == "tarball\n"


def test_tarball_哈希不符时终止(tmp_path: Path, capsys) -> None:
    archive = tmp_path / "repos" / "pkg.tar.gz"
    archive.parent.mkdir(parents=True)
    with tarfile.open(archive, "w:gz") as bundle:
        payload = tmp_path / "payload.txt"
        payload.write_text("x\n", encoding="utf-8")
        bundle.add(payload, arcname="payload.txt")
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {"0" * 64}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "哈希不符" in capsys.readouterr().err
    assert not (tmp_path / "ingredient/uboot/1.0").exists()


def test_git_同步带慢速中止参数() -> None:
    """git 自身没有整体超时，同步时带上低速判定，链路断了不会一直等。"""
    argv = _git_network_argv(30)
    assert "http.lowSpeedTime=30" in argv
    assert f"http.lowSpeedLimit={GIT_LOW_SPEED_LIMIT}" in argv


def test_tarball_未声明哈希时终止(tmp_path: Path, capsys) -> None:
    """缺 sha256、hash 与 --allow-unpinned 时停在下载之前。"""
    archive = tmp_path / "repos" / "pkg.tar.gz"
    archive.parent.mkdir(parents=True)
    with tarfile.open(archive, "w:gz") as bundle:
        payload = tmp_path / "payload.txt"
        payload.write_text("x\n", encoding="utf-8")
        bundle.add(payload, arcname="payload.txt")

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    captured = capsys.readouterr()
    assert "未声明哈希" in captured.err
    assert "--allow-unpinned" in captured.err
    assert not (tmp_path / "ingredient/uboot/1.0").exists()


def test_tarball_allow_unpinned_放行无哈希来源(tmp_path: Path, capsys) -> None:
    archive = tmp_path / "repos" / "pkg.tar.gz"
    archive.parent.mkdir(parents=True)
    with tarfile.open(archive, "w:gz") as bundle:
        source = tmp_path / "pkg-1.0"
        write(source, "version.txt", "unpinned\n")
        bundle.add(source, arcname="pkg-1.0")

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
  pantry: []
""",
    )
    assert fetch(tmp_path, "--allow-unpinned") == 0
    assert "未经校验" in capsys.readouterr().err
    text = (tmp_path / "ingredient/uboot/1.0/version.txt").read_text(encoding="utf-8")
    assert text == "unpinned\n"


def test_tarball_拒绝越界成员(tmp_path: Path, capsys) -> None:
    """成员名带 .. 的归档不得写出解包目录。"""
    archive = tmp_path / "repos" / "evil.tar.gz"
    archive.parent.mkdir(parents=True)
    with tarfile.open(archive, "w:gz") as bundle:
        member = tarfile.TarInfo("../escaped.txt")
        member.size = 2
        bundle.addfile(member, io.BytesIO(b"x\n"))
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "越界" in capsys.readouterr().err
    assert not (tmp_path / "ingredient/escaped.txt").exists()


def test_tarball_拒绝穿过符号链接写到外部(tmp_path: Path, capsys) -> None:
    """包内绝对符号链接指向解包目录之外时，后续成员不越过它写入。"""
    outside = tmp_path / "outside"
    outside.mkdir()
    archive = tmp_path / "repos" / "evil.tar.gz"
    archive.parent.mkdir(parents=True)
    with tarfile.open(archive, "w:gz") as bundle:
        directory = tarfile.TarInfo("pkg-1.0/etc")
        directory.type = tarfile.DIRTYPE
        directory.mode = 0o755
        bundle.addfile(directory)
        link = tarfile.TarInfo("pkg-1.0/etc/evil")
        link.type = tarfile.SYMTYPE
        link.linkname = str(outside)
        bundle.addfile(link)
        payload = tarfile.TarInfo("pkg-1.0/etc/evil/pwned.txt")
        payload.size = 2
        bundle.addfile(payload, io.BytesIO(b"x\n"))
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "解包目录外" in capsys.readouterr().err
    assert not (outside / "pwned.txt").exists()


def test_tarball_接受根目录条目(tmp_path: Path) -> None:
    """``tar -C dir -cf x.tar .`` 会写出 ./ 成员，不误判为越界。"""
    source = tmp_path / "tree"
    write(source, "version.txt", "rooted\n")
    archive = tmp_path / "repos" / "pkg.tar.gz"
    archive.parent.mkdir(parents=True)
    require("tar")
    subprocess.run(
        ["tar", "-C", str(source), "--transform", "s|^\\./|pkg-1.0/|", "-czf", str(archive), "."],
        check=True,
    )
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    text = (tmp_path / "ingredient/uboot/1.0/version.txt").read_text(encoding="utf-8")
    assert text == "rooted\n"


def test_zip_归档解包(tmp_path: Path) -> None:
    archive = tmp_path / "repos" / "pkg.zip"
    archive.parent.mkdir(parents=True)
    with zipfile.ZipFile(archive, "w") as bundle:
        bundle.writestr("pkg-1.0/version.txt", "zipped\n")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    text = (tmp_path / "ingredient/uboot/1.0/version.txt").read_text(encoding="utf-8")
    assert text == "zipped\n"


def test_zip_拒绝越界成员(tmp_path: Path, capsys) -> None:
    archive = tmp_path / "repos" / "evil.zip"
    archive.parent.mkdir(parents=True)
    with zipfile.ZipFile(archive, "w") as bundle:
        bundle.writestr("../escaped.txt", "x\n")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    uboot:
      version: "1.0"
      source: tarball
      url: file://{archive}
      sha256: {digest}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "越界" in capsys.readouterr().err
    assert not (tmp_path / "ingredient/escaped.txt").exists()


def test_pantry_从归档解出成员并校验(tmp_path: Path) -> None:
    vendor = tmp_path / "pantry" / "demo" / "vendor.tar"
    vendor.parent.mkdir(parents=True)
    payload = tmp_path / "bdwlan.bin"
    payload.write_bytes(b"board-data\n")
    with tarfile.open(vendor, "w") as bundle:
        bundle.add(payload, arcname="image/bdwlan.bin")
    digest = hashlib.sha256(b"board-data\n").hexdigest()

    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient: {{}}
  pantry:
    - id: bdwlan.bin
      from: archive:vendor.tar
      steps:
        - {{op: extract, member: image/bdwlan.bin}}
      hash: sha256:{digest}
""",
    )
    assert fetch(tmp_path) == 0
    stored = tmp_path / "pantry/demo/bdwlan.bin"
    assert stored.read_bytes() == b"board-data\n"


def test_pantry_归档成员缺失时终止(tmp_path: Path, capsys) -> None:
    vendor = tmp_path / "pantry" / "demo" / "vendor.tar"
    vendor.parent.mkdir(parents=True)
    payload = tmp_path / "bdwlan.bin"
    payload.write_bytes(b"board-data\n")
    with tarfile.open(vendor, "w") as bundle:
        bundle.add(payload, arcname="image/bdwlan.bin")
    recipe(
        tmp_path,
        """hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient: {}
  pantry:
    - id: bdwlan.bin
      from: archive:vendor.tar
      steps:
        - {op: extract, member: image/other.bin}
""",
    )
    assert fetch(tmp_path) == 1
    assert "缺少成员" in capsys.readouterr().err


def test_local_来源就地读取(tmp_path: Path) -> None:
    """local 源码留在配方目录，ingredient 下不再出现副本。"""
    source = tmp_path / "recipe/demo/mainline/hal"
    write(source, "main.c", "int main;\n")
    recipe(
        tmp_path,
        """hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    hal:
      version: "1.0"
      source: local
      path: recipe/demo/mainline/hal
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    assert not (tmp_path / "ingredient/hal/1.0").exists()


def test_local_来源缺失时终止(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        """hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    hal:
      version: "1.0"
      source: local
      path: recipe/demo/mainline/hal
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "local 来源缺失" in capsys.readouterr().err


def test_prebuilt_来源逐项校验并解包(tmp_path: Path, capsys) -> None:
    """GKI 产物按 artifacts 清单下载到缓存、校验 SHA256，并把两份归档展开到约定目录。"""
    upstream = tmp_path / "repos" / "gki"
    upstream.mkdir(parents=True)
    (upstream / "Image").write_bytes(b"image-bytes")
    (upstream / "vmlinux.symvers").write_bytes(b"0x1\tsym\tvmlinux\tEXPORT_SYMBOL\t\n")

    headers_tar = upstream / "kernel-headers.tar.gz"
    autoconf = tmp_path / "headers-src" / "kernel-headers" / "include/generated/autoconf.h"
    autoconf.parent.mkdir(parents=True)
    autoconf.write_text("#define CONFIG_MODULES 1\n", encoding="utf-8")
    with tarfile.open(headers_tar, "w:gz") as bundle:
        bundle.add(
            tmp_path / "headers-src" / "kernel-headers",
            arcname="kernel-headers",
        )
    dlkm_tar = upstream / "system_dlkm_staging_archive.tar.gz"
    module = tmp_path / "dlkm-src" / "flatten/lib/modules/demo.ko"
    module.parent.mkdir(parents=True)
    module.write_bytes(b"ko")
    with tarfile.open(dlkm_tar, "w:gz") as bundle:
        bundle.add(tmp_path / "dlkm-src" / "flatten", arcname="flatten")

    hashes = {
        name: hashlib.sha256((upstream / name).read_bytes()).hexdigest()
        for name in (
            "Image",
            "vmlinux.symvers",
            "kernel-headers.tar.gz",
            "system_dlkm_staging_archive.tar.gz",
        )
    }
    artifacts = "\n".join(f"        {name}: {digest}" for name, digest in hashes.items())
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: gki, libc: bionic}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: prebuilt
      url: file://{upstream}
      artifacts:
{artifacts}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 0
    target = tmp_path / "ingredient/kernel/1.0"
    assert (target / "Image").read_bytes() == b"image-bytes"
    assert (target / "headers/include/generated/autoconf.h").is_file()
    assert (target / "system_dlkm/flatten/lib/modules/demo.ko").is_file()
    assert not (target / "kernel-headers.tar.gz").exists()

    assert fetch(tmp_path) == 0
    assert "prebuilt 就绪" in capsys.readouterr().out


def test_prebuilt_哈希不符时终止(tmp_path: Path, capsys) -> None:
    upstream = tmp_path / "repos" / "gki"
    upstream.mkdir(parents=True)
    (upstream / "Image").write_bytes(b"changed")
    recipe(
        tmp_path,
        f"""hardware: {{kernel_flavor: gki, libc: bionic}}
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: prebuilt
      url: file://{upstream}
      artifacts:
        Image: {"0" * 64}
  pantry: []
""",
    )
    assert fetch(tmp_path) == 1
    assert "哈希不符" in capsys.readouterr().err
    assert not (tmp_path / "ingredient/kernel/1.0").exists()
