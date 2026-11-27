.. zephyr:board:: ch579m_evt

Overview
********

The `WCH`_ CH579M EVT board is built around the CH579 microcontroller, an Arm Cortex-M0 SoC with
250 KiB of flash, 32 KiB of RAM, a full-speed USB device controller and UARTs. The `CH579 datasheet`_
describes the SoC.

Hardware
********

The CPU runs at 32 MHz, directly from the external 32 MHz crystal.

Supported Features
==================

.. zephyr:board-supported-hw::

Other drivers of the SoC, for example the SPI controllers, the ADC and the radio, are not supported
yet.

Connections and IOs
===================

UART1
-----

* TX = PA9
* RX = PA8

These pins are also the serial channel of the ISP bootloader, so the UART console and the programming
share the header of the board.

USB
---

* D+ = PB10
* D- = PB11

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The board has no on-board debug adapter and no runner is provided. The boot ROM of the SoC has an ISP
mode that is used to program the flash through the USB port or the UART. Build an application as
usual (see :ref:`build_an_application`) and program the resulting :file:`zephyr.bin` with an ISP
tool for the CH57x family, for example the open source ``isp55e0``.

The flash is split into a 64 KiB partition for a bootloader and two image slots of 93 KiB each, so
that an application can also be built for MCUboot. An application that is not meant for a bootloader
is linked at the start of the flash.

Flashing
========

The board has no LED that is described in the devicetree. A useful check is the
:zephyr:code-sample:`usb-cdc-acm` sample, which enumerates as a CDC ACM serial port on the USB
connector:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/usb/cdc_acm
   :board: ch579m_evt
   :goals: build

Program :file:`build/zephyr/zephyr.bin` with the ISP tool and reset the board. A serial port
appears on the host that echoes the characters that are sent to it.

References
**********

.. target-notes::

.. _WCH: https://www.wch-ic.com
.. _CH579 datasheet: https://www.wch-ic.com/products/CH579.html
