# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Exercise real displayd/ACK/input-ready ordering with a blocked panel owner."""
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


def wait_for(check, timeout=6):
    deadline = time.monotonic() + timeout
    while not check():
        assert time.monotonic() < deadline, "startup test condition timed out"
        time.sleep(0.02)


def run_case(displayd, quill, splash, width, height, case):
    with tempfile.TemporaryDirectory(prefix="rm-startup-release-") as directory:
        root = Path(directory)
        log = root / "stderr"
        marker = root / "ui-ready"
        (root / "gate").touch()
        (root / "mode").write_text("color_full_gpu_ghost\n")
        arguments = [displayd, "--backend", "quill", "--quill-library", quill,
                     "--socket", str(root / "frame.sock"), "--socket-uid", str(os.getuid()),
                     "--socket-gid", str(os.getgid()), "--ink-socket", str(root / "ink.sock"),
                     "--pid-file", str(root / "pid"), "--metrics-file", str(root / "metrics"),
                     "--mode-file", str(root / "mode"), "--startup-image", splash,
                     "--startup-gate-active", str(root / "gate"),
                     "--startup-ready-request", str(root / "request"),
                     "--startup-ready", str(marker), "--startup-quiet-ms", "100"]
        clients = []
        mappings = []

        def connect():
            client = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            clients.append(client)
            client.settimeout(1.0)  # Unchanged Android frame client deadline.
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
            mappings.append(pixels)
            pixels[:] = bytes([255, 255, 255, 255]) * (width * height)
            return client

        def present(client, sequence):
            packet = struct.pack("<IHHQQIIIIIIQQ", 0x524D4652, 3, 64,
                                 sequence, time.monotonic_ns(), 0, 1 << 8, 1, 0,
                                 1, width * 4, 0, 0)
            client.sendall(packet + struct.pack("<iiii", 0, 0, width, height))
            while True:
                ack = struct.unpack("<IHHiIQ", client.recv(24))
                if ack[3] == 2:  # Unsolicited exact repaint push, not an ACK.
                    continue
                assert ack[3] in (0, 1) and ack[5] == sequence, ack
                break

        with log.open("w") as output:
            daemon = subprocess.Popen(arguments, stdout=output, stderr=output,
                                      env={**os.environ, "RM_STARTUP_TEST_DIR": directory})
            try:
                wait_for(lambda: "phase=service-ready" in log.read_text())
                client = connect()
                present(client, 1)
                (root / "hold").touch()
                (root / "request").touch()
                wait_for(lambda: "requested fresh exact Android frame" in log.read_text())
                present(client, 2)
                wait_for(lambda: (root / "blocked").exists())
                assert not marker.exists(), "input released at enqueue, before physical clean"
                # The old synchronous release fails the very first ACK here.
                # Keep the panel blocked beyond its one-second client deadline.
                for sequence in range(3, 16):
                    present(client, sequence)
                    assert not marker.exists(), "input escaped the startup gate"
                    time.sleep(0.1)
                if case == "reconnect":
                    client.close()
                    client = connect()
                    present(client, 1)
                if case == "failure":
                    (root / "fail").touch()
                (root / "release").touch()
                if case != "success":
                    wait_for(lambda: "final Home repaint retry:" in log.read_text())
                    assert not marker.exists(), "failed/stale completion released input"
                    wait_for(lambda: log.read_text().count(
                        "requested fresh exact Android frame") >= 2)
                    present(client, 2 if case == "reconnect" else 16)
                wait_for(marker.exists)
                assert "current-boot UI ready; input may release" in log.read_text()
                assert "Broken pipe" not in log.read_text()
                present(client, 3 if case == "reconnect" else 17)
            except BaseException:
                print(log.read_text(), file=sys.stderr)
                raise
            finally:
                (root / "release").touch()
                for client in clients:
                    client.close()
                for pixels in mappings:
                    pixels.close()
                daemon.terminate()
                daemon.wait(timeout=12)
        assert daemon.returncode == 0, log.read_text()


if __name__ == "__main__":
    executable, library, image, display_width, display_height = sys.argv[1:]
    for scenario in ("success", "failure", "reconnect"):
        run_case(executable, library, image, int(display_width), int(display_height), scenario)
        print(f"startup release {scenario}: ACKs live, physical completion gated")
