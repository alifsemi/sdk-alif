
.. _spi-flash-test:

SPI-Flash Test
###############

Overview
********

This is the test application to test and verify the Flash Read,Write and Erase opearations over OSPI interface.
The OSPI driver placed under *modules/hal/alif/drivers*.

As of current h/w support 16bit Data Frame Size been applied for R/W.

Flash driver will be chosen based on configuration in ospi-flash node.

Currently supported Flash devices are :
       1. ISSI IS25WX Flash
       2. Macronix MX66UW Flash


Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/spi_flash
   :board: alif_e8_dk/ae822fa0e5597xx0/rtss_he
   :goals: build
   :gen-args: -S ospi-flash
   :compact:

Runtime XiP read verification
*****************************

.. warning::

   The default test sequence erases the entire external flash. Use a spare
   device or back up its contents before running the sample.

Test 5 uses the 1024-byte pattern written by Test 3. It enables XiP, copies the
mapped data, disables XiP and reads the same region with ``flash_read()``.
Both reads must match the pattern. A mismatch reports the first failing byte.

Runtime XiP configuration
=========================

Both IS25WX and MX66UW start in indirect mode by default. The sample enables both
options below in ``prj.conf`` by default. The first enables Zephyr's
``flash_ex_op()`` interface. The second makes the Alif XiP operations
available through that interface.

.. list-table:: Configuration for the flash tests
   :header-rows: 1

   * - ``CONFIG_FLASH_EX_OP_ENABLED``
     - ``CONFIG_ALIF_OSPI_FLASH_XIP``
     - Behaviour
   * - ``n``
     - ``n``
     - Run the indirect flash tests only.
   * - ``y``
     - ``n``
     - Skip Test 5. XiP requests return ``-ENOTSUP``.
   * - ``y``
     - ``y``
     - Run the indirect flash tests and Test 5.
   * - ``n``
     - ``y``
     - Invalid combination. XiP depends on the extended flash interface.

Test 5 calls ``flash_ex_op()`` with ``FLASH_ALIF_EX_OP_XIP_ENABLE`` to
acquire exclusive access. Start mapped reads only after this call succeeds.
Once all mapped reads finish, call ``FLASH_ALIF_EX_OP_XIP_DISABLE`` through
the same interface before using indirect operations again. If disabling
XiP fails, the driver retains exclusive access so the caller can retry.

Boot XiP Image from Flash
*************************

To boot an image from OSPI Flash using XiP mode, enable these configurations:

.. code-block:: cfg

   CONFIG_FLASH_EX_OP_ENABLED=y
   CONFIG_ALIF_OSPI_FLASH_XIP=y
   CONFIG_ALIF_OSPI_FLASH_BOOT_XIP_IMAGE=y

When booting an XiP image from OSPI Flash, the application does not run the
read, write, or erase test cases. This avoids modifying the flash contents that
hold the bootable binary.


Sample Output
=============

.. code-block:: console

	ospi1@83002000 OSPI flash testing
	========================================

	Test 1: Flash erase
	Flash erase succeeded!

	Test 1: Flash write
	Attempting to write 4 bytes

	Test 1: Flash read
	Data read matches data written. Good!!

	Test 2: Flash Full Erase
	Successfully Erased whole Flash Memory
	Total errors after reading erased chip = 0

	Test 3: Flash erase
	Flash erase succeeded!

	Test 3: Flash write
	Attempting to write 1024 bytes

	Test 3: Flash read
	Data read matches data written. Good!!

	Test 4: write sector 16384
	Test 4: write sector 20480

	Sec4: Read and Verify written data

	Test 4: read sector 16384

	Data read matches data written. Good!!
	Sec5: Read and Verify written data

	Test 4: read sector 20480
	Data read matches data written. Good!!

	Test 4: Erase Sector 4 and 5
	Flash Erase from Sector 16384 Size to Erase 8192

	Multi-Sector erase succeeded!

	Test 4: read sector 16384
	Total errors after reading erased Sector 4 = 0

	Test 4: read sector 20480
	Total errors after reading erased Sector 5 = 0

	Multi-Sector Erase Test Succeeded !

	Test 5: XiP read
	XiP and indirect reads matched all 1024 bytes.
