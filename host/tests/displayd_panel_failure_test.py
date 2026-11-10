# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""A real asynchronous panel failure must trigger Restart=on-failure."""
import array
import mmap
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def wait_for(check, timeout=8):
    deadline = time.monotonic() + timeout
    while not check():
        if time.monotonic() >= deadline:
            raise AssertionError("panel failure test condition timed out")
        time.sleep(0.02)


def run_case(displayd, quill, width, height, fail):
    with tempfile.TemporaryDirectory(prefix="rm-panel-exit-") as directory:
        root = Path(directory)
        log = root / "stderr"
        client = None
        pixels = None
        args = [displayd, "--backend", "quill", "--quill-library", quill,
                "--socket", str(root / "frame.sock"),
                "--socket-uid", str(os.getuid()), "--socket-gid", str(os.getgid()),
                "--ink-socket", str(root / "ink.sock"), "--pid-file", str(root / "pid"),
                "--metrics-file", str(root / "metrics"),
                "--direct-render-node", str(root / "no-render-node"),
                "--mode-file", str(root / "mode")]
        (root / "mode").write_text("color_full\n")
        with log.open("w") as output:
            daemon = subprocess.Popen(args, stdout=output, stderr=output,
                                      env={**os.environ, "RM_STARTUP_TEST_DIR": directory})
            try:
                wait_for(lambda: "phase=service-ready" in log.read_text())
                client = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
                client.settimeout(5)
                client.connect(str(root / "frame.sock"))
                client.sendall(struct.pack("<IHHIIIIII", 0x524D4652, 3, 32,
                                           width, height, width * 4, 1, 0x38, 0))
                hello, control, _, _ = client.recvmsg(32, socket.CMSG_SPACE(4))
                assert struct.unpack("<IHHiIQII", hello)[3] == 0
                fds = array.array("i")
                for level, kind, payload in control:
                    if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                        fds.frombytes(payload)
                assert len(fds) == 1
                pixels = mmap.mmap(fds[0], width * height * 4)
                os.close(fds[0])
                pixels[:] = bytes([255, 255, 255, 255]) * (width * height)
                (root / "hold").touch()
                packet = struct.pack("<IHHQQIIIIIIQQ", 0x524D4652, 3, 64,
                                     1, time.monotonic_ns(), 0, (1 << 2) | (1 << 5),
                                     1, 0, 1, width * 4, 0, 0)
                client.sendall(packet + struct.pack("<iiii", 0, 0, width, height))
                while True:
                    ack = struct.unpack("<IHHiIQ", client.recv(24))
                    if ack[3] == 2:
                        continue
                    assert ack[3] in (0, 1) and ack[5] == 1, ack
                    break
                wait_for(lambda: (root / "blocked").exists())
                if fail:
                    (root / "fail").touch()
                (root / "release").touch()
                if fail:
                    daemon.wait(timeout=12)
                    assert "panel queue: Quill could not synchronize" in log.read_text()
                else:
                    wait_for(lambda: "color-full synchronized" in log.read_text())
                    daemon.terminate()
                    daemon.wait(timeout=12)
                return daemon.returncode
            except BaseException:
                print(log.read_text(), file=sys.stderr)
                raise
            finally:
                (root / "release").touch()
                if daemon.poll() is None:
                    daemon.terminate()
                    try:
                        daemon.wait(timeout=12)
                    except subprocess.TimeoutExpired:
                        daemon.kill()
                        daemon.wait(timeout=3)
                if client is not None:
                    client.close()
                if pixels is not None:
                    pixels.close()


if __name__ == "__main__":
    displayd, quill, width, height = sys.argv[1:]
    healthy = run_case(displayd, quill, int(width), int(height), False)
    failed = run_case(displayd, quill, int(width), int(height), True)
    print(f"healthy shutdown status={healthy}; asynchronous panel failure status={failed}", flush=True)
    assert healthy == 0, "normal shutdown must remain successful"
    assert failed == 1, "panel failure must exit unsuccessfully so systemd restarts displayd"
