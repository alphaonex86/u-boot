.. SPDX-License-Identifier: GPL-2.0+

Realtek Luna (RTL9601D, RTL9602C) GPON ONUs
===========================================

Boards: HSGQ X111W (RTL9602C, 128 MiB DDR2), VSOL V2801RGW (RTL9602C, 64 MiB),
HSGQ X100DG (RTL9601D, 32 MiB). RLX (MIPS-I compatible) core, SPI-NOR boot.

Boot flow
---------

Two ways in:

* **U-Boot proper alone** (``luna_<board>_defconfig``): a legacy image the
  unit's own boot loader chain-loads; it trusts the clocks and DRAM it is given.
* **SPL + U-Boot proper** (add ``configs/luna_spl.config``): the SPL replaces
  the unit's first-stage loader from the reset vector. The flash holds the SPL
  at 0 (padded to 32 KiB) and U-Boot proper as an LZ4 legacy image at
  ``CONFIG_LUNA_SPL_PAYLOAD_OFFS`` (0x8000).

The SPL
-------

A board is data: ``board/realtek/luna/spl_<board>.c`` lists the register
operations from reset to a trained DRAM (PLLs, DRAM controller and PHY, mode
registers, ZQ, DQ training, bus and size test), its clocks and, on the
RTL9601D, the bond-id table that sets them. ``arch/mips/mach-luna/spl*.c`` is
the common code.

* The watchdog is armed at the first instruction and re-armed at every step;
  it stays armed into U-Boot proper, which stops it once relocated.
* Every step is printed on the UART with its raw register readbacks, and kept
  in a CRC-sealed record at the top of the on-chip SRAM (0xbf007f00).
* A failure (poll timeout, DQ window, dead byte lane, data or address bus,
  size alias, SPI, payload, exception) or a watchdog reset moves the next boot
  one rung down a finite ladder of safer settings: write-tap scan, slower
  memory, CPU down, SPI-F at its reset clock, half the DRAM accepted.
* When the last rung failed, the watchdog is stopped and the report
  (``SPL-EXHAUSTED``, one ``SPL-TRY`` line per rung) repeats on the UART.
* With ``CONFIG_LUNA_SPL_ATTEMPT_LOG`` (diagnostic builds) each event is also a
  16-byte slot appended to flash without an erase, so a reset that loses the
  SRAM still advances the ladder.

A running boot loader can chain-load the SPL without touching flash: copy it to
the SRAM at 0xbf000000, write ``0x4c52414d`` ("LRAM") at 0xbf007ff0 and the
uncached DRAM address of U-Boot proper's legacy image at 0xbf007ff4, then jump
to 0xbf000000. The SPL consumes the word, takes U-Boot proper from that address
and keeps its flash log off.

Console lines a tool can parse::

    FAIL <fault> at <step>, detail 0x<hex>
    SPL-RECORD boots=<n> rung=<r> state=<s> good=<r> warn=0x<bits> dram=<MiB>MiB
    SPL-TRY rung=<r> cpu=<MHz> mem=<MHz> step=<step> fault=<fault> detail=0x<hex>
    SPL-OK rung=<r> entry 0x<addr>
    SPL-EXHAUSTED ...

Building
--------

::

    make luna_x111w_defconfig luna_spl.config
    make CROSS_COMPILE=<mips toolchain prefix>

``spl/u-boot-spl.bin`` must stay within 24 KiB (``CONFIG_SPL_MAX_SIZE``);
U-Boot proper is packed with ``lz4 -12`` into a legacy image (compression 5).
