/****
 * Sming Framework Project - Open Source framework for high efficiency native ESP8266 development.
 * Created 2015 by Skurydin Alexey
 * http://github.com/SmingHub/Sming
 * All files of the Sming Core are provided under the LGPL v3 license.
 *
 * FtpDataStream.h
 *
 ****/

#pragma once

#include "FtpServerConnection.h"
#include "Network/TcpConnection.h"

/*
	RFC959:

	User-DTP listens on data port when required.

	Server is responsible for creating the data connection.

	The server MUST close the data connection under the following conditions:

		1. The server has completed sending data in a transfer mode
		that requires a close to indicate EOF.

		2. The server receives an ABORT command from the user.

		3. The port specification is changed by a command from the user.

		4. The control connection is closed legally or otherwise.

		5. An irrecoverable error condition occurs.

	Otherwise the close is a server option, the exercise of which the
	server must indicate to the user-process by either a 250 or 226
	reply only.
*/
class FtpDataStream : public TcpConnection
{
public:
	explicit FtpDataStream(FtpServerConnection& control) : TcpConnection(true), control(&control)
	{
		// Limit the wait for the connection to be established (in poll intervals of 2 seconds)
		setTimeOut(10);
	}

	~FtpDataStream()
	{
		if(control == nullptr) {
			return;
		}
		control->dataStreamDestroyed(this);
		if(!connected) {
			control->response(425, F("Unable to open data connection"));
		}
	}

	/**
	 * @brief Called when the control connection is going away
	 *
	 * The transfer is aborted and this object must not access the control connection again.
	 */
	void detachControl()
	{
		control = nullptr;
		completed = true;
		close();
	}

	err_t onConnected(err_t err) override
	{
		connected = (err == ERR_OK);
		setTimeOut(300);
		return TcpConnection::onConnected(err);
	}

	void finishTransfer()
	{
		// close() may destroy this object, so don't access any members afterwards
		auto ctrl = control;
		close();
		if(ctrl != nullptr) {
			ctrl->dataTransferFinished(this);
		}
	}

	void response(int code, String text = nullptr)
	{
		if(control != nullptr) {
			control->response(code, text);
		}
	}

	void onReadyToSendData(TcpConnectionEvent sourceEvent) override
	{
		// Also called when the control connection gets an ACK, possibly before we're connected
		if(!connected) {
			return;
		}

		if(completed) {
			finishTransfer();
		} else {
			transferData(sourceEvent);
		}
	}

	virtual void transferData(TcpConnectionEvent)
	{
	}

protected:
	FtpServerConnection* control; ///< nullptr once the control connection has gone
	bool completed{false};

private:
	bool connected{false};
};
