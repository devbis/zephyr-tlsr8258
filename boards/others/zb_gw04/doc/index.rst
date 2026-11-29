.. zephyr:board:: zb_gw04

Overview
********

The ZB-GW04 is a Zigbee USB coordinator stick with an EFR32MG21 and a CH340 USB-UART bridge.
It ships with a Gecko Bootloader in the first 16 KiB of flash and an EmberZNet NCP image. The
board has no 32.768 kHz crystal, so the low-frequency clocks run from the LFRCO. The board
definition was written for revision 1.2.

Hardware
********

- EFR32MG21 at 80 MHz with a 38.4 MHz HFXO
- USART0 on PB1 (TX) and PB0 (RX) to the CH340, 115200 baud, no flow control
- No buttons or LEDs are described; the BOOT button holds the chip in the Gecko Bootloader

Flash map
*********

======== ======== ========
Start    Size     Use
======== ======== ========
0x00000  16 KiB   Gecko Bootloader
0x04000  500 KiB  Application
0xa8000  32 KiB   Zigbee storage
======== ======== ========

Flashing
********

The board has no debug connector in use. Pack the application as a GBL image and send it to
the Gecko Bootloader over the UART:

.. code-block:: console

   west build -b zb_gw04 samples/zigbee/zigbee_shell -- \
     -DEXTRA_CONF_FILE="coordinator_znp.conf;coordinator_znp_zb_gw04.conf"
   universal-silabs-flasher --device /dev/ttyUSB0 --probe-methods bootloader:115200 \
     flash --firmware zephyr.gbl

The GBL image holds the ``zephyr.bin`` contents as one program tag at 0x4000. Enter the
bootloader by holding BOOT while plugging in the USB cable.

Building the Zigbee shell
*************************

The :zephyr_file:`samples/zigbee/zigbee_shell` sample builds a Z-Stack coordinator for this
board with the ``coordinator_znp.conf`` and ``coordinator_znp_zb_gw04.conf`` configuration files.
The host UART is the ``zigbee,ncp-uart`` chosen node, USART0.
