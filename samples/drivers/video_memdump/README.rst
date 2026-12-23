.. _video_memdump:

Video Memory Dump (no USB)
##########################

Overview
********

This sample is a version of ``video_uvc`` without USB. It brings up the OV5640
over the LP-CAM parallel interface and, each time SW2 is pressed, captures a
full-resolution JPEG into a DTCM buffer. It then dumps the buffer over the
console. The HE core captures and dumps at 76.8 MHz, because 38.4 MHz overflows
the CPI FIFO. Between captures it idles at 9.6 MHz or, optionally, enters STOP
mode.

Building and Running
********************

The sample supports the E1C and B1 StartKits.

.. code-block:: console

   west build -b alif_e1c_sk/ae1c1f4051920hh/rtss_he \
       alif/samples/drivers/video_memdump
   west flash

For the B1 StartKit, use ``alif_b1_sk/ab1c1f4m51820ph0/rtss_he``. The sample
needs the Zephyr OV5640 JPEG support and the ``video_alif`` driver change that
returns the JPEG length, or an error for a corrupted frame, in ``bytesused``.

The sample was verified with the Adafruit OV5640 camera breakout, with its
XCLK jumper set to ``EXT``: the sensor settings assume the clock that the
sample drives on the XCLK pin.

Usage
*****

Open the console and press SW2 to start a capture. On both StartKits, SW2 is
connected to LPGPIO0 (P15_0) and a press gives a falling edge. The pad pull-up
is enabled in ``boards/video_config.overlay``.

Each capture logs the buffer address and size, then prints the whole JPEG as
framed hex::

   ==JPEG_BEGIN size=<N>==
   <hex bytes...>
   ==JPEG_END==

If ``CONFIG_VIDEO_MEMDUMP_HEX_CONSOLE`` is disabled, only the last 48 bytes of
the JPEG are logged.

You can press SW2 at any time. A press during a capture or a dump is
remembered and starts another capture when the current one is done.

``CONFIG_VIDEO_MEMDUMP_DEEP_SLEEP`` selects one of two use cases:

* Use STOP mode (use case 1) to keep battery consumption low.
* Use the low-clock idle (use case 2) to start the capture as soon as possible
  after the SW2 interrupt. Raising the clock takes milliseconds, but a wakeup
  from STOP mode boots the SoC and initializes the sensor again.

**Use case 1: STOP mode** (``CONFIG_VIDEO_MEMDUMP_DEEP_SLEEP=y``, set in ``prj.conf``)

#. SW2 wakes the SoC from STOP mode. The wakeup is a reset, so the system
   clock is back at 76.8 MHz and the sensor is initialized again.
#. The sensor captures and discards ``CONFIG_VIDEO_MEMDUMP_WARMUP_FRAMES``
   warm-up frames. The OV5640 auto gain starts low, so the first frame would
   be dark. The picture is then taken and dumped over the UART.
#. The clock is lowered to 9.6 MHz, and the system waits
   ``CONFIG_VIDEO_MEMDUMP_DEEP_SLEEP_DELAY`` seconds for another SW2 press. A
   press during this time only raises the clock back to 76.8 MHz, which is much
   faster than a wakeup, and the capture starts at once without warm-up frames.
#. If SW2 is not pressed, the SoC goes back to STOP mode, which is the Zephyr
   ``SOFT_OFF`` power state. S2RAM cannot be used, because it needs a TCM boot
   and the HE core boots from MRAM. The wakeup source and the power profile are
   set by the ``aipm_off`` and ``off_profile_soft_off`` nodes in
   ``boards/video_config.overlay``.

**Use case 2: low-clock idle** (``CONFIG_VIDEO_MEMDUMP_DEEP_SLEEP=n``)

#. After the dump, the clock is lowered to 9.6 MHz and the system waits for SW2.
#. SW2 raises the clock to 76.8 MHz. The picture is taken and dumped, and the
   clock is lowered again.

The sensor stays initialized while the SoC is awake, so only the first capture
after a boot runs the warm-up frames. Both use cases give pictures with the
same exposure.

Before you press SW2, start logging the console to a file. Wait until
``==JPEG_END==`` has been received. Then rebuild the image with the included
``capture.py`` script, which needs only Python 3 and its standard library. Run
it from this sample's directory:

.. code-block:: console

   python3 capture.py /path/to/capture.log /path/to/frame.jpg

Both paths are required. The script extracts the first framed JPEG and checks
its byte count and its SOI and EOI markers. If the dump is incomplete or
invalid, it reports the error and does not write an image. You can open the
output in any image viewer. Do not commit captured logs or images.

Keep ``CONFIG_LOG_PRINTK=n``, so that the dump goes straight to the console
and does not overflow the deferred log buffer.

To skip the full hex dump, disable ``CONFIG_VIDEO_MEMDUMP_HEX_CONSOLE``. You
can then read the buffer with a debugger, starting from the logged address.

UART speed
**********

Dumping a 500 KB frame takes about 90 s at 115200 baud and about 12 s at
921600 baud. The console is ``&uart2``, set to 921600 baud in
``boards/video_config.overlay``. For the board default of 115200 baud, remove
its ``current-speed``.

The UART is clocked from the APB clock, which follows the CPU clock profile:
19.2 MHz when the CPU runs at 76.8 MHz, and 2.4 MHz when it runs at 9.6 MHz.
Baud rates up to 921600 therefore work only at 76.8 MHz. For this reason, the
sample boots at 76.8 MHz (``aipm_run_default``) and prints only at that clock.
It lowers the clock after its last message, once the deferred log output has
been written.

Keep the VIDEO log level at INF. Driver debug messages are printed while the
clock is being switched, and they would be garbled.

Set the same baud rate in your terminal. If characters are missing from the
log, use a plain logger instead, for example:

.. code-block:: console

   stty -F /dev/ttyUSB0 921600 raw -echo && cat /dev/ttyUSB0 > uart.log
