/****
 * Sming Framework Project - Open Source framework for high efficiency native ESP8266 development.
 * Created 2015 by Skurydin Alexey
 * http://github.com/SmingHub/Sming
 * All files of the Sming Core are provided under the LGPL v3 license.
 *
 * FtpDataRetrieve.h
 *
 ****/

#pragma once

#include "FtpDataStream.h"
#include "FileSystem.h"

class FtpDataRetrieve : public FtpDataStream
{
public:
	FtpDataRetrieve(FtpServerConnection& connection, const String& fileName)
		: FtpDataStream(connection), file(fileOpen(fileName, File::ReadOnly))
	{
	}

	~FtpDataRetrieve()
	{
		fileClose(file);
	}

	void transferData(TcpConnectionEvent) override
	{
		if(completed) {
			return;
		}
		char buf[1024];
		size_t size = std::min(sizeof(buf), size_t(getAvailableWriteSize()));
		if(size == 0) {
			return;
		}
		int len = fileRead(file, buf, size);
		if(len < 0) {
			response(451, F("File read error"));
			close();
			return;
		}
		int written = write(buf, len, TCP_WRITE_FLAG_COPY);
		if(written < len) {
			// Send the rest next time
			fileSeek(file, std::max(written, 0) - len, SeekOrigin::Current);
		}
		if(fileIsEOF(file)) {
			completed = true;
			finishTransfer();
		}
	}

private:
	FileHandle file;
};
