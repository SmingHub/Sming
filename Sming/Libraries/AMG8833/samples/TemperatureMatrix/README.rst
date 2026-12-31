Temperature Matrix
==================

A simple demonstrating how to handle interrupts with the Melopero AMG8833 sensor.
The sensor communicates through I2C. Connection scheme::
 
	Microcontroller ----------- Melopero AMG8833
		       3.3V ----------- VIN
		       GND  ----------- GND
		       SCL  ----------- SCL
		       SDA  ----------- SDA
	 a valid INT Pin----------- INT

Host I2C replay
---------------

The Host emulator can replay recorded I2C transactions without a sensor. From this directory::

	make SMING_ARCH=Host I2C_TRACE=host-i2c.trace

The supplied trace covers initialization and thermistor readings rising from 25 C to
30 C, then falling to -10 C in 1 C steps. The next poll reports end-of-trace; extend
the file with additional transactions to continue.
It does not simulate the sensor interrupt pin or the interrupt matrix.
See :doc:`/_inc/Sming/Arch/Host/README` for the trace format and limitations.
