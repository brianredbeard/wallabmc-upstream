# SPDX-FileCopyrightText: © 2026 Red Hat, LLC
# SPDX-License-Identifier: Apache-2.0

"""Exercise the daemon's UART protocol with only system(3) replaced."""

import os
import pty
import select
import struct
import subprocess
import sys
import time
import unittest

FRAME = struct.Struct("<IIBBBB250sBI")
STATUS, OFF, RESTART = 6, 1, 8
REQUEST, REPLY = 1, 2


class PowerRequestTest(unittest.TestCase):
    def start_daemon(self, command, status):
        self.master, slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, slave)
        env = dict(os.environ, SOMD_TEST_COMMAND=command, SOMD_TEST_STATUS=str(status))
        daemon = subprocess.Popen(
            [sys.argv[1], "-f", "-d", os.ttyname(slave)],
            stderr=subprocess.PIPE, env=env,
        )

        def stop():
            daemon.kill()
            daemon.communicate(timeout=2)

        self.addCleanup(stop)
        self.assertTrue(select.select([daemon.stderr], [], [], 2)[0], "daemon startup")
        self.assertIn(b"somd started", daemon.stderr.readline())

    def send(self, task, command):
        os.write(self.master, FRAME.pack(
            0xA55AAA55, task, REQUEST, command, 0, 0, b"",
            REQUEST ^ command, 0xBDBABDBA,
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


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
