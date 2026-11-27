# SPDX-FileCopyrightText: © 2026 Red Hat, LLC
# SPDX-License-Identifier: Apache-2.0

"""Exercise the production tty protocol with a temporary sysfs tree and a fake system(3)."""

import os
import pty
import select
import signal
import struct
import subprocess
import sys
import time
import tempfile
import unittest
from pathlib import Path

FRAME = struct.Struct("<IIBBBB250sBI")
STATUS, OFF, RESTART, PVT = 6, 1, 8, 5
REQUEST, REPLY = 1, 2


class DaemonTest(unittest.TestCase):
    def setUp(self):
        self.fixture = tempfile.TemporaryDirectory()
        self.addCleanup(self.fixture.cleanup)
        self.root = Path(self.fixture.name)
        self.mode = self.root / "sys/kernel/reboot/mode"
        self.mode.parent.mkdir(parents=True)
        self.mode.write_text("cold\n")

    def start_daemon(self, command="", status=0, terminate=False):
        self.master, slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, slave)
        env = dict(os.environ, SOMD_TEST_COMMAND=command, SOMD_TEST_STATUS=str(status),
                   SOMD_TEST_TERMINATE=str(int(terminate)))
        daemon = subprocess.Popen(
            [str(Path(sys.argv[1]).resolve()), "-f", "-d", os.ttyname(slave)],
            stderr=subprocess.PIPE, env=env, cwd=self.root,
        )

        def stop():
            daemon.kill()
            daemon.communicate(timeout=2)

        self.addCleanup(stop)
        self.assertTrue(select.select([daemon.stderr], [], [], 2)[0], "daemon startup")
        self.assertIn(b"somd started", daemon.stderr.readline())

        return daemon

    def send(self, task, command, result=0, data=b""):
        checksum = REQUEST ^ command ^ len(data)
        for byte in data:
            checksum ^= byte
        os.write(self.master, FRAME.pack(
            0xA55AAA55, task, REQUEST, command, result, len(data), data,
            checksum, 0xBDBABDBA,
        ))

    def check_reply(self, task, command, result, data=b""):
        frame = bytearray()
        deadline = time.monotonic() + 2
        while len(frame) != FRAME.size:
            ready = select.select([self.master], [], [], max(0, deadline - time.monotonic()))
            self.assertTrue(ready[0], "missing reply")
            frame.extend(os.read(self.master, FRAME.size - len(frame)))
        header, tag, kind, cmd, rc, size, payload, checksum, tail = FRAME.unpack(frame)
        expected_checksum = REPLY ^ command ^ len(data)
        for byte in data:
            expected_checksum ^= byte
        self.assertEqual((header, tag, kind, cmd, rc, size, checksum, tail),
                         (0xA55AAA55, task, REPLY, command, result, len(data),
                          expected_checksum, 0xBDBABDBA))
        self.assertEqual(payload[:size], data)

    def check_power(self, command, program, status):
        self.start_daemon(program, status)
        self.send(42, command)
        self.check_reply(42, command, 1 if status else 0)
        # The next frame must be the response to our status query. A spurious
        # completion NOTIFY or a daemon that exits early fails here.
        self.send(43, STATUS)
        self.check_reply(43, STATUS, 0, b"WBMC\x01")

    def test_poweroff_rejected(self):
        self.check_power(OFF, "/sbin/poweroff", 256)

    def test_restart_rejected(self):
        self.check_power(RESTART, "/sbin/reboot", 256)

    def test_poweroff_scheduled(self):
        self.check_power(OFF, "/sbin/poweroff", 0)

    def test_restart_scheduled(self):
        self.check_power(RESTART, "/sbin/reboot", 0)

    def test_invalid_power_fields(self):
        self.start_daemon()
        for cmd in (OFF, RESTART):
            for result, data in ((9, b""), (0, b"x")):
                with self.subTest(cmd=cmd, result=result, data=data):
                    self.send(44, cmd, result, data)
                    self.check_reply(44, cmd, 2)

    def test_restart_requires_cold_mode(self):
        self.start_daemon()
        for value in ("warm", "soft", None):
            with self.subTest(mode=value):
                if value is None:
                    self.mode.unlink()
                else:
                    self.mode.write_text(value + "\n")
                self.send(45, RESTART)
                self.check_reply(45, RESTART, 3)
                if value is not None:
                    self.assertEqual(self.mode.read_text(), value + "\n")

    def test_term_during_shutdown_preserves_ack(self):
        daemon = self.start_daemon("/sbin/poweroff", 0, terminate=True)
        self.send(46, OFF)
        self.check_reply(46, OFF, 0)
        self.assertEqual(daemon.wait(timeout=2), -signal.SIGTERM)

    def hwmon(self, index, label, **attributes):
        device = self.root / f"sys/class/hwmon/hwmon{index}"
        device.mkdir(parents=True)
        (device / "label").write_text(label + "\n")
        for name, value in attributes.items():
            (device / name).write_text(value + "\n")

    def test_hwmon_labels(self):
        self.hwmon(8, "CPU Core Temperature", temp1_input="48500")
        self.hwmon(1, "FAN", fan1_input="1900")
        self.hwmon(7, "npu_vdd", temp1_input="41250")
        self.hwmon(0, "Other", temp1_input="99999")
        self.start_daemon()
        self.send(47, PVT)
        self.check_reply(47, PVT, 0, struct.pack("<iii", 48500, 41250, 1900))

    def test_missing_or_invalid_hwmon(self):
        self.hwmon(3, "npu_vdd", temp1_input="25 junk")
        self.hwmon(1, "FAN")
        self.start_daemon()
        self.send(48, PVT)
        self.check_reply(48, PVT, 0, struct.pack("<iii", -1, -1, -1))


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
