"""Runs `ai-usage update` offline: a stub curl serves install.sh and a tarball of this checkout."""

import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

root, cli = Path(sys.argv[1]), Path(sys.argv[2])

CURL = """#!/bin/sh
[ -e "$STUB/offline" ] && exit 22
for last; do :; done
case "$last" in
  */install.sh) cat "$STUB/install.sh" ;;
  *.tar.gz) while [ "$1" != -o ]; do shift; done; cp "$STUB/source.tar.gz" "$2" ;;
  *) exit 22 ;;
esac
"""

with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    stub, bindir = tmp / "stub", tmp / "my prefix" / "bin"
    stub.mkdir()
    bindir.mkdir(parents=True)
    shutil.copy(root / "install.sh", stub)
    with tarfile.open(stub / "source.tar.gz", "w:gz") as tar:
        for name in ("CMakeLists.txt", "include", "src", "assets", "tests"):
            tar.add(root / name, f"ai-usage-main/{name}")
    for name, text in {"curl": CURL, "systemctl": "#!/bin/sh\nexit 1\n"}.items():
        (stub / name).write_text(text)
        (stub / name).chmod(0o755)
    shutil.copy(cli, bindir / "ai-usage")
    env = dict(os.environ, STUB=str(stub), PATH=f"{stub}:{os.environ['PATH']}", HOME=str(tmp / "home"))

    def update(binary):
        return subprocess.run([binary, "update"], env=env, capture_output=True, text=True)

    (stub / "offline").touch()
    failed = update(bindir / "ai-usage")
    assert failed.returncode != 0, "a failed download must fail the update"
    assert not (bindir / "ai-usage-tui").exists()
    (stub / "offline").unlink()

    done = update(bindir / "ai-usage")
    assert done.returncode == 0, done.stdout + done.stderr
    for name in ("ai-usage", "ai-usage-tui", "ai-usage-gtk"):
        assert os.access(bindir / name, os.X_OK), name
    unit = (bindir.parent / "share/systemd/user/ai-usage-quota.service").read_text()
    assert f'ExecStart="{bindir}/ai-usage" ' in unit, unit
    assert not (tmp / "home").exists(), "must install next to the running binary, not in ~/.local"

    elsewhere = tmp / "build"
    elsewhere.mkdir()
    shutil.copy(cli, elsewhere / "ai-usage")
    assert update(elsewhere / "ai-usage").returncode != 0, "a build-tree binary has no prefix to update"
print("update test passed")
