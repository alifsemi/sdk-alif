.. zephyr:code-sample:: i2s-tdm
   :name: I2S TDM
   :relevant-api: i2s_interface

   Loop back 16 TDM slots on one I2S master.

Overview
********

This sample runs the DesignWare I2S block as a master in TDM mode. The
application requests TDM with ``I2S_FMT_DATA_FORMAT_PCM_SHORT`` and
``channels`` set to the slot count. Each frame holds 16 slots. Slot ``n``
carries the value ``n + 1``, so the first received line is ``1 2 3 ... 16``.

Short serial data out to serial data in on the same controller. Do not use
the onboard microphones or the codec.

Building and Running
********************

TDM mode is supported on Alif Ensemble E8 only (``CONFIG_I2S_DW_TDM``).
Use the ``i2s-duplex`` snippet to enable ``i2s3`` in interrupt mode, and short
``J9.0`` to ``J9.3`` on the E8 DevKit (loopback SDI with SDO).

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/i2s_tdm
   :board: alif_e8_dk/ae822fa0e5597xx0/rtss_hp
   :goals: build
   :gen-args: -S i2s-duplex
   :compact:
