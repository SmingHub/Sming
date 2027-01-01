/*
 * Host I2C transaction replay for TwoWire.
 */

#pragma once

#include <Wire.h>

class IDataSourceStream;

namespace HostI2cReplay
{
/**
 * @brief Load a transaction trace, replacing any previous replay.
 * @retval false The trace is invalid; subsequent transactions fail.
 */
bool load(IDataSourceStream* source);
bool load(IDataSourceStream& source);

/**
 * @brief Disable replay and restore the normal Host I2C behavior.
 */
void disable();

/** @brief Report bus status if replay is enabled. */
bool status(TwoWire::Status& result);

/** @brief Handle a transaction if replay is enabled. */
bool write(uint8_t address, const uint8_t* data, size_t length, bool sendStop, TwoWire::Error& result);
bool read(uint8_t address, uint8_t* data, size_t length, bool sendStop, TwoWire::Error& result);
} // namespace HostI2cReplay
