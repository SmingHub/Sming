/*
 * Host I2C transaction replay for TwoWire.
 */

#include "HostI2cReplay.h"
#include <hostlib/hostmsg.h>
#include <Data/Stream/DataSourceStream.h>
#include <Data/Stream/HostFileStream.h>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace
{
enum class State { Uninitialized, Disabled, Ready, Failed };

IDataSourceStream* trace;
std::unique_ptr<IDataSourceStream> traceOwner;
std::string tracePath;
unsigned lineNumber;
State state{State::Uninitialized};

struct Transaction {
	char direction{};
	unsigned address{};
	unsigned stop{};
	unsigned length{};
	TwoWire::Error result{TwoWire::I2C_ERR_SUCCESS};
	std::vector<uint8_t> data;
};

void fail(const char* message)
{
	host_printf("I2C replay: %s:%u: %s\n", tracePath.c_str(), lineNumber, message);
	state = State::Failed;
}

bool parseNumber(const std::string& token, unsigned max, unsigned& result)
{
	if(token.empty()) {
		return false;
	}
	size_t start = 0;
	int base = 10;
	if(token.size() > 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) {
		start = 2;
		base = 16;
	}
	unsigned value = 0;
	for(size_t i = start; i < token.size(); ++i) {
		char c = token[i];
		unsigned digit;
		if(c >= '0' && c <= '9') {
			digit = c - '0';
		} else if(base == 16 && c >= 'a' && c <= 'f') {
			digit = c - 'a' + 10;
		} else if(base == 16 && c >= 'A' && c <= 'F') {
			digit = c - 'A' + 10;
		} else {
			return false;
		}
		if(digit >= unsigned(base) || digit > max || value > (max - digit) / unsigned(base)) {
			return false;
		}
		value = value * unsigned(base) + digit;
	}
	result = value;
	return true;
}

bool nextTransaction(Transaction& transaction)
{
	std::string line;
	while(true) {
		int c = trace->read();
		if(c != -1 && c != '\n') {
			line += char(c);
			continue;
		}
		if(c == -1 && line.empty()) {
			break;
		}
		++lineNumber;
		if(!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		auto comment = line.find('#');
		if(comment != std::string::npos) {
			line.erase(comment);
		}
		std::istringstream input(line);
		std::vector<std::string> fields;
		std::string field;
		while(input >> field) {
			fields.push_back(field);
		}
		if(fields.empty()) {
			line.clear();
			continue;
		}

		unsigned error;
		if(fields.size() < 5 || (fields[0] != "W" && fields[0] != "R") ||
		   !parseNumber(fields[1], 0x7f, transaction.address) || !parseNumber(fields[2], 1, transaction.stop) ||
		   !parseNumber(fields[3], TwoWire::BUFFER_LENGTH, transaction.length) ||
		   !parseNumber(fields[4], TwoWire::I2C_ERR_LINE_BUSY, error) ||
		   (error != TwoWire::I2C_ERR_SUCCESS && error != TwoWire::I2C_ERR_ADDR_NACK &&
			error != TwoWire::I2C_ERR_DATA_NACK && error != TwoWire::I2C_ERR_LINE_BUSY)) {
			fail("invalid transaction header");
			return false;
		}
		transaction.direction = fields[0][0];
		transaction.result = static_cast<TwoWire::Error>(error);
		auto expectedBytes =
			(transaction.direction == 'W' || error == TwoWire::I2C_ERR_SUCCESS) ? transaction.length : 0;
		if(fields.size() != 5 + expectedBytes) {
			fail("incorrect number of data bytes");
			return false;
		}
		for(size_t i = 5; i < fields.size(); ++i) {
			unsigned byte;
			if(!parseNumber(fields[i], 0xff, byte)) {
				fail("invalid data byte");
				return false;
			}
			transaction.data.push_back(byte);
		}
		return true;
	}
	fail(trace->isFinished() ? "end of trace" : "error reading trace");
	return false;
}

bool enabled()
{
	if(state == State::Uninitialized) {
		const char* path = std::getenv("I2C_TRACE");
		if(path == nullptr) {
			state = State::Disabled;
		} else {
			traceOwner.reset(new HostFileStream(path));
			HostI2cReplay::load(traceOwner.get());
		}
	}
	return state != State::Disabled;
}

bool replay(char direction, uint8_t address, const uint8_t* written, uint8_t* received, size_t length, bool sendStop,
			TwoWire::Error& result)
{
	if(!enabled()) {
		return false;
	}
	result = TwoWire::I2C_ERR_LINE_BUSY;
	if(state == State::Failed) {
		return true;
	}

	Transaction transaction;
	if(!nextTransaction(transaction)) {
		return true;
	}
	if(transaction.direction != direction || transaction.address != address || transaction.stop != unsigned(sendStop) ||
	   transaction.length != length) {
		host_printf("I2C replay: %s:%u: expected %c address 0x%02x stop %u length %u, "
					"got %c address 0x%02x stop %u length %zu\n",
					tracePath.c_str(), lineNumber, transaction.direction, transaction.address, transaction.stop,
					transaction.length, direction, unsigned(address), unsigned(sendStop), length);
		state = State::Failed;
		return true;
	}
	if(direction == 'W') {
		for(size_t i = 0; i < length; ++i) {
			if(transaction.data[i] != written[i]) {
				host_printf("I2C replay: %s:%u: byte %zu: expected 0x%02x, got 0x%02x\n", tracePath.c_str(), lineNumber,
							i, unsigned(transaction.data[i]), unsigned(written[i]));
				state = State::Failed;
				return true;
			}
		}
	} else if(transaction.result == TwoWire::I2C_ERR_SUCCESS) {
		for(size_t i = 0; i < length; ++i) {
			received[i] = transaction.data[i];
		}
	}
	result = transaction.result;
	return true;
}
} // namespace

namespace HostI2cReplay
{
bool load(IDataSourceStream* source)
{
	lineNumber = 0;
	if(source == nullptr || !source->isValid()) {
		if(source == traceOwner.get()) {
			trace = source;
		} else {
			traceOwner.reset();
			trace = source;
		}
		tracePath = trace == nullptr ? "" : trace->getName().c_str();
		fail("invalid trace stream");
		return false;
	}
	if(traceOwner && source != traceOwner.get()) {
		traceOwner.reset();
	}
	trace = source;
	tracePath = trace->getName().c_str();
	if(source->seekFrom(0, SeekOrigin::Start) < 0) {
		fail("cannot seek trace");
		return false;
	}
	state = State::Ready;
	return true;
}

bool load(IDataSourceStream& source)
{
	return load(&source);
}

void disable()
{
	traceOwner.reset();
	trace = nullptr;
	state = State::Disabled;
}

bool status(TwoWire::Status& result)
{
	if(!enabled()) {
		return false;
	}
	result = state == State::Ready ? TwoWire::I2C_OK : TwoWire::I2C_SDA_HELD_LOW;
	return true;
}

bool write(uint8_t address, const uint8_t* data, size_t length, bool sendStop, TwoWire::Error& result)
{
	return replay('W', address, data, nullptr, length, sendStop, result);
}

bool read(uint8_t address, uint8_t* data, size_t length, bool sendStop, TwoWire::Error& result)
{
	return replay('R', address, nullptr, data, length, sendStop, result);
}
} // namespace HostI2cReplay
