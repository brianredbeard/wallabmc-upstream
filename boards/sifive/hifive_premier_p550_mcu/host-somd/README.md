<!-- SPDX-FileCopyrightText: © 2026 Red Hat, LLC -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# somd — SOM Protocol Daemon

Host-side daemon for the HiFive Premier P550 that responds to the BMC's
UART protocol. Without it, the BMC has no way to know the host OS is running.

## Background

The P550 carrier board has a dedicated UART link between the STM32 BMC
(MCU UART4, PC10/PC11) and the EIC7700X SoC (SoC UART2, 0x50920000).
The BMC sends 267-byte framed messages to query host status, read
temperatures, and coordinate shutdown/reboot. The host must respond —
otherwise the BMC marks the SOM as offline.

The original ESWIN vendor Linux image included a proprietary daemon for
this purpose. Since WallaBMC replaces the vendor MCU firmware and targets
standard Linux distributions (RHEL, Fedora) that lack the vendor daemon,
`somd` provides the host-side implementation.

The host daemon and BMC share the 267-byte frame definition in
`src/eswin/hfp_protocol.h`.

## What it does

- Listens on the selected SoC UART2 tty at 115200 8N1
- Receives 267-byte framed requests from the BMC
- Replies to `CMD_BOARD_STATUS` (0x06) — keepalive acknowledgment
- Replies to `CMD_PVT_INFO` (0x05) with CPU and NPU temperatures in millidegrees
  Celsius and fan speed in RPM. It reads `temp1_input` from hwmon devices labeled
  `CPU Core Temperature` and `npu_vdd`, and `fan1_input` from the device labeled
  `FAN`. An unavailable reading is `-1`.
- Replies `UNSUPPORTED` to unrecognized commands

For a graceful power-off or restart, somd runs `/sbin/poweroff` or
`/sbin/reboot` and replies with the command result. Success means the OS
accepted the request. The P550 OpenSBI system-reset driver sends the final
POWER_OFF or RESTART notification after Linux finishes shutting down.
Install a version of OpenSBI that implements this P550 UART handshake.

On the BMC shell use `som status`, `som temp`, `power shutdown`, or
`power restart`. Install this daemon before using the graceful operations.
It advertises the OpenSBI completion handshake in its BOARD_STATUS reply, the
ASCII signature `WBMC` followed by a capabilities byte with bit 0 set.
WallaBMC can still poll an older daemon but refuses to issue it a power
request because it can send a premature completion.

A P550 restart requires `/sys/kernel/reboot/mode` to report `cold`.
The daemon reads this setting before invoking reboot and returns
`UNSUPPORTED` if it cannot confirm cold mode. OpenSBI's final RESTART
notification authorizes a rail power cycle. Requesting a graceful restart
of a powered-off host returns an error.

A graceful operation holds the host power lock while it waits for the
command reply and a matching final notification. If either times out, or
the host rejects the request, the BMC reports an error and leaves the
rails and reset line alone. The default completion timeout is 60 seconds.
Use `power force-off` or `reset` explicitly if recovery is necessary.

OpenSBI notifications carry no transaction ID. WallaBMC ignores them
outside a matching BMC-initiated operation to avoid acting on late or
unsolicited completions. If a shutdown started locally on Linux leaves
the host halted, use the BMC's explicit power or reset command.

## Build

Native build on the RISC-V host (no dependencies beyond libc):

```bash
make
```

Run the native protocol and pseudo-terminal tests with `make test` (Python 3
and a GNU-compatible linker are required for the tests).

Cross-compile from another machine:

```bash
make CC=riscv64-linux-gnu-gcc
```

## Identify the host UART and install the service

The management link uses SoC UART2 at MMIO address `0x50920000`. Linux
assigns the tty number from the kernel device tree. On vendor images this
is usually `ttyS2`. On upstream kernels it may be `ttyS1`. Identify the
line with the matching address:

```bash
sudo cat /proc/tty/driver/serial
```

For example, a line starting with `1:` and containing `mmio:0x50920000`
identifies `/dev/ttyS1`. Use that tty as the service instance:

```bash
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now somd@ttyS1.service
```

The template binds both its device dependency and its `-d` argument to
the chosen tty. When upgrading an installation of the former `somd.service`,
stop and disable it before starting the instance.

For foreground logging stop the service and run:

```bash
sudo systemctl stop somd@ttyS1.service
sudo ./somd -f -v -d /dev/ttyS1
```
