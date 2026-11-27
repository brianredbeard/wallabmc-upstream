# HiFive Premier P550 flashing and debugging

Connect the debug USB-C port (J23). Its FT4232H exposes four interfaces.

| Interface | Connection |
| --- | --- |
| A (`if00`) | EIC7700X JTAG when J53 is open |
| B (`if01`) | STM32F407 BMC JTAG |
| C (`if02`) | SoC UART0 console when the UART mux selects USB |
| D (`if03`) | BMC USART3 console, including the Zephyr shell |

Both serial consoles run at 115200 baud, 8N1. On Linux, select the
`if02` or `if03` entry for this adapter under `/dev/serial/by-id/`.

## Flash WallaBMC

From the repository root, build and flash both MCUboot and its signed
application through channel B.

```sh
west build -p --sysbuild -b hifive_premier_p550_mcu
west flash --runner openocd
```

To flash a CI build, extract `wallabmc-firmware-hifive_premier_p550_mcu`
from a successful [firmware build](https://github.com/tenstorrent-riscv-software/wallabmc/actions/workflows/build.yml).
Set `cfg` to the board configuration path, then run these commands from the
extracted directory.

```sh
cfg=/path/to/wallabmc/boards/sifive/hifive_premier_p550_mcu/support/openocd.cfg
openocd -f "$cfg" -c 'program mcuboot.hex verify' \
    -c 'program wallabmc.signed.hex verify reset exit'
```

To restore the original BMC image, download SiFive’s [STM32F407VET6_BMC.elf](https://github.com/sifiveinc/hifive-premier-p550-tools/tree/master/mcu-firmware)
and use the same configuration.

```sh
openocd -f "$cfg" -c 'program STM32F407VET6_BMC.elf verify reset exit'
```

## Debug the SoC

With the host powered on and J53 open, select the SoC before loading the
configuration. Channel A exposes the four P550 harts as a single GDB target.

```sh
openocd -c 'set P550_TARGET soc' -f "$cfg"
```

From a RISC-V-capable GDB, run `target extended-remote localhost:3333`,
then `info threads` to list the harts.
