#if defined(ARCH_HOST) && defined(TEST_HOST_I2C_REPLAY)

#include <HostTests.h>
#include <HostI2cReplay.h>
#include <Wire.h>

namespace
{
constexpr const char* tracePath = SMING_HOME "/../tests/HostTests/resource/i2c-replay.trace";
constexpr const char* malformedPath = SMING_HOME "/../tests/HostTests/resource/i2c-replay-invalid.trace";
} // namespace

class I2cReplayTest : public TestGroup
{
public:
	I2cReplayTest() : TestGroup(_F("Host I2C replay"))
	{
	}

	void execute() override
	{
		TEST_CASE("Transactions and recorded device errors")
		{
			REQUIRE(HostI2cReplay::load(tracePath));
			REQUIRE(Wire.status() == TwoWire::I2C_OK);
			REQUIRE(Wire.requestFrom(uint8_t(0x69), uint8_t(0), true) == 0);
			Wire.beginTransmission(0x69);
			Wire.write(uint8_t(0x0e));
			REQUIRE(Wire.endTransmission(false) == TwoWire::I2C_ERR_SUCCESS);
			REQUIRE(Wire.requestFrom(uint8_t(0x69), uint8_t(1), true) == 1);
			REQUIRE(Wire.available() == 1);
			REQUIRE(Wire.peek() == 0x90);
			REQUIRE(Wire.read() == 0x90);
			REQUIRE(Wire.available() == 0);
			TwoWire otherBus;
			otherBus.begin();
			REQUIRE(otherBus.requestFrom(uint8_t(0x68), uint8_t(3), false) == 3);
			REQUIRE(otherBus.read() == 0);
			REQUIRE(otherBus.read() == 0xab);
			REQUIRE(otherBus.read() == 255);

			Wire.beginTransmission(0x69);
			REQUIRE(Wire.endTransmission() == TwoWire::I2C_ERR_ADDR_NACK);
			REQUIRE(Wire.requestFrom(uint8_t(0x69), uint8_t(1), true) == 0);
			REQUIRE(Wire.available() == 0);
			Wire.beginTransmission(0x69);
			REQUIRE(Wire.endTransmission() == TwoWire::I2C_ERR_LINE_BUSY);
			REQUIRE(Wire.status() == TwoWire::I2C_SDA_HELD_LOW);
		}

		TEST_CASE("Mismatches and exhausted traces fail closed")
		{
			REQUIRE(HostI2cReplay::load(tracePath));
			Wire.beginTransmission(0x68);
			Wire.write(uint8_t(0x0e));
			REQUIRE(Wire.endTransmission(false) == TwoWire::I2C_ERR_LINE_BUSY);
			Wire.beginTransmission(0x69);
			Wire.write(uint8_t(0x0e));
			REQUIRE(Wire.endTransmission(false) == TwoWire::I2C_ERR_LINE_BUSY);

			REQUIRE(HostI2cReplay::load(tracePath));
			Wire.beginTransmission(0x69);
			Wire.write(uint8_t(0x0f));
			REQUIRE(Wire.endTransmission(false) == TwoWire::I2C_ERR_LINE_BUSY);

			REQUIRE(HostI2cReplay::load(tracePath));
			Wire.beginTransmission(0x69);
			Wire.write(uint8_t(0x0e));
			REQUIRE(Wire.endTransmission(true) == TwoWire::I2C_ERR_LINE_BUSY);

			REQUIRE(HostI2cReplay::load(tracePath));
			REQUIRE(Wire.requestFrom(uint8_t(0x69), uint8_t(1), true) == 0);

			REQUIRE(HostI2cReplay::load(tracePath));
			Wire.beginTransmission(0x69);
			REQUIRE(Wire.endTransmission(false) == TwoWire::I2C_ERR_LINE_BUSY);
		}

		TEST_CASE("Invalid and missing traces fail closed")
		{
			REQUIRE(HostI2cReplay::load(malformedPath));
			Wire.beginTransmission(0x69);
			Wire.write(uint8_t(0x0e));
			REQUIRE(Wire.endTransmission(false) == TwoWire::I2C_ERR_LINE_BUSY);
			REQUIRE(!HostI2cReplay::load(SMING_HOME "/../tests/HostTests/resource/no-such-i2c-trace"));
			Wire.beginTransmission(0x69);
			REQUIRE(Wire.endTransmission() == TwoWire::I2C_ERR_LINE_BUSY);
		}

		HostI2cReplay::disable();
	}
};

void REGISTER_TEST(I2cReplay)
{
	registerGroup<I2cReplayTest>();
}

#endif
