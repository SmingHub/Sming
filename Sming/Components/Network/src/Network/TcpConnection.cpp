/****
 * Sming Framework Project - Open Source framework for high efficiency native ESP8266 development.
 * Created 2015 by Skurydin Alexey
 * http://github.com/SmingHub/Sming
 * All files of the Sming Core are provided under the LGPL v3 license.
 *
 * TcpConnection.cpp
 *
 ****/

#include "TcpConnection.h"
#include <Network/Ssl/Factory.h>
#include <Data/Stream/DataSourceStream.h>
#include "NetUtils.h"
#include <WString.h>
#include <lwip/dns.h>

#define debug_tcp_e(fmt, ...) debug_e("TCP %p " fmt, this, ##__VA_ARGS__)
#define debug_tcp_w(fmt, ...) debug_w("TCP %p " fmt, this, ##__VA_ARGS__)
#define debug_tcp_i(fmt, ...) debug_i("TCP %p " fmt, this, ##__VA_ARGS__)
#define debug_tcp_d(fmt, ...) debug_d("TCP %p " fmt, this, ##__VA_ARGS__)

#ifdef DEBUG_TCP_EXTENDED
#define debug_tcp_ext(fmt, ...) debug_tcp_d(fmt, ##__VA_ARGS__)
#else
#define debug_tcp_ext(fmt, ...) debug_none(fmt, ##__VA_ARGS__)
#endif

struct TcpConnection::DnsLookup {
	TcpConnection* con;
	int port;
};

TcpConnection::~TcpConnection()
{
	autoSelfDestruct = false;

	// A hostname lookup may still be in flight. Mark it cancelled so the LWIP
	// callback skips the user handler and simply frees the lookup object.
	if(dnsLookup != nullptr) {
		dnsLookup->con = nullptr;
		dnsLookup = nullptr;
	}

	close();

	delete ssl;

	debug_tcp_d("~connection");

	if(destroyedDelegate) {
		destroyedDelegate(*this);
	}
}

void TcpConnection::freePcb()
{
	if(tcp == nullptr) {
		return;
	}

	auto pcb = tcp;
	tcp = nullptr;

	tcp_arg(pcb, nullptr);
	tcp_sent(pcb, nullptr);
	tcp_recv(pcb, nullptr);
	tcp_err(pcb, nullptr);
	tcp_poll(pcb, nullptr, 0);
	tcp_accept(pcb, nullptr);

	if(tcp_close(pcb) != ERR_OK) {
		tcp_abort(pcb);
	}
}

void TcpConnection::staticDnsResponse(const char* name, LWIP_IP_ADDR_T* ipaddr, void* arg)
{
	auto look = static_cast<DnsLookup*>(arg);
	if(look == nullptr) {
		return;
	}
	if(look->con != nullptr) {
		look->con->dnsLookup = nullptr;
		look->con->internalOnDnsResponse(name, ipaddr, look->port);
	}
	delete look;
}

bool TcpConnection::sslCreateSession()
{
	if(ssl != nullptr) {
		return true;
	}

	if(Ssl::factory == nullptr) {
		debug_tcp_e("SSL required, no factory");
		return false;
	}

	ssl = new Ssl::Session;
	if(ssl == nullptr) {
		return false;
	}

	sslInitSession(*ssl);
	return true;
}

bool TcpConnection::connect(const String& server, int port, bool useSsl)
{
	if(dnsLookup != nullptr) {
		debug_tcp_e("connect: DNS lookup already in progress");
		return false;
	}

	if(tcp == nullptr) {
		auto tcpNew = tcp_new();
		if(tcpNew == nullptr) {
			debug_e("Out of TCP connections");
			return false;
		}
		initialize(tcpNew);
	}

	this->useSsl = useSsl;
	if(useSsl) {
		if(!sslCreateSession()) {
			freePcb();
			return false;
		}
		ssl->hostName = server;
	}

	debug_tcp_d("connect to \"%s:%d\"", server.c_str(), port);
	canSend = false; // Wait for connection

	ip_addr_t addr;
	dnsLookup = new DnsLookup{this, port};
	err_t dnslook = dns_gethostbyname(server.c_str(), &addr, staticDnsResponse, dnsLookup);
	if(dnslook == ERR_INPROGRESS) {
		// Operation pending - see internalOnDnsResponse()
		return true;
	}

	// Synchronous resolve or error: the lookup object is no longer needed.
	delete dnsLookup;
	dnsLookup = nullptr;

	if(dnslook != ERR_OK) {
		freePcb();
		return false;
	}
	return internalConnect(addr, port);
}

bool TcpConnection::connect(IpAddress addr, uint16_t port, bool useSsl)
{
	if(tcp == nullptr) {
		auto tcpNew = tcp_new();
		if(tcpNew == nullptr) {
			debug_e("Out of TCP connections");
			return false;
		}
		initialize(tcpNew);
	}

	this->useSsl = useSsl;
	if(useSsl && !sslCreateSession()) {
		freePcb();
		return false;
	}

	return internalConnect(addr, port);
}

void TcpConnection::setTimeOut(uint16_t waitTimeOut)
{
	debug_tcp_d("timeout updating: %d -> %d", timeOut, waitTimeOut);
	timeOut = waitTimeOut;
}

err_t TcpConnection::onReceive(pbuf* buf)
{
	if(buf == nullptr) {
		debug_tcp_d("received: (null)");
	} else {
		debug_tcp_d("received: %d bytes", buf->tot_len);
		trySend(eTCE_Received);
	}

	return ERR_OK;
}

err_t TcpConnection::onSent([[maybe_unused]] uint16_t len)
{
	debug_tcp_d("sent: %u", len);

	if(tcp != nullptr) {
		debug_tcp_ext("%d %d", tcp->state, tcp->flags); // WRONG!
		trySend(eTCE_Sent);
	}

	return ERR_OK;
}

err_t TcpConnection::onPoll()
{
	if(sleep >= timeOut && timeOut != USHRT_MAX) {
		debug_tcp_d("connection closed by timeout: %d (from %d)", sleep, timeOut);

		close();
		return ERR_TIMEOUT;
	}

	trySend(eTCE_Poll);

	return ERR_OK;
}

err_t TcpConnection::onConnected(err_t err)
{
	if(err != ERR_OK) {
		debug_tcp_d("connected error status: %d", err);
	} else {
		debug_tcp_d("connected");
	}

	canSend = true;
	if(err == ERR_OK) {
		trySend(eTCE_Connected);
	} else {
		close();
	}

	return ERR_OK;
}

void TcpConnection::onError([[maybe_unused]] err_t err)
{
	if(ssl != nullptr) {
		ssl->close();
	}
	debug_tcp_d("connection error: %d", err);
}

void TcpConnection::onReadyToSendData(TcpConnectionEvent sourceEvent)
{
	if(sourceEvent != eTCE_Poll) {
		debug_tcp_d("onReadyToSendData: %d", sourceEvent);
	}
}

int TcpConnection::write(const char* data, int len, uint8_t apiflags)
{
	err_t err;

	if(ssl != nullptr) {
		len = ssl->write(reinterpret_cast<const uint8_t*>(data), len);
		err = (len < 0) ? len : ERR_OK;
	} else {
		u16_t available = getAvailableWriteSize();
		if(available < len) {
			if(available == 0) {
				return ERR_MEM;
			}

			len = available;
		}

		err = tcp_write(tcp, data, len, apiflags);
	}

	if(err < 0) {
		debug_tcp_ext("connection failed with err %d (\"%s\")", err, lwip_strerr(err));
		return err;
	}

	debug_tcp_ext("connection send: %d", len);
	return len;
}

int TcpConnection::write(IDataSourceStream* stream)
{
	if(ssl != nullptr && !ssl->isConnected()) {
		// wait until the SSL handshake is done.
		return 0;
	}

	// Send data from DataStream
	size_t total = 0;
	unsigned pushCount = 0;
	while((tcp_sndqueuelen(tcp) < TCP_SND_QUEUELEN) && !stream->isFinished() && (pushCount < 25)) {
		size_t available = getAvailableWriteSize();
		if(available == 0) {
			break;
		}

		char buffer[NETWORK_SEND_BUFFER_SIZE];
		auto bytesRead = stream->readMemoryBlock(buffer, std::min(sizeof(buffer), available));
		if(bytesRead == 0) {
			if(pushCount == 0 && stream->available() != 0) {
				pushCount = 1; // the stream has data but it is not ready yet, wait for next poll to try again
			}
			break;
		}

		++pushCount;

		int bytesWritten = write(buffer, bytesRead, TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE);
		debug_tcp_d("Written: %d, Available: %u, isFinished: %d, PushCount: %u", bytesWritten, available,
					stream->isFinished(), pushCount);

		if(bytesWritten < 0) {
			break;
		}

		if(bytesWritten == 0) {
			continue;
		}

		total += size_t(bytesWritten);
		stream->seek(bytesWritten);
	}

	if(pushCount == 0) {
		debug_tcp_d("WAIT FOR FREE SPACE");
	} else {
		flush();
	}

	return total;
}

void TcpConnection::close()
{
	if(ssl != nullptr) {
		ssl->close();
	}

	if(tcp != nullptr) {
		debug_tcp_d("connection closing");

		tcp_poll(tcp, staticOnPoll, 1);
		tcp_arg(tcp, nullptr); // reset pointer to close connection on next callback
		tcp = nullptr;

		onClosed();
	}

	// Always evaluate the self-destruct condition: close() is also reached from
	// error-handling paths after the pcb has already been released, and the
	// autoSelfDestruct contract requires `delete this` to happen there too.
	checkSelfFree();
}

void TcpConnection::initialize(tcp_pcb* pcb)
{
	assert(pcb != nullptr);

	tcp = pcb;
	sleep = 0;
	canSend = true;

	tcp_nagle_disable(tcp);
	tcp_arg(tcp, this);

	tcp_sent(tcp, [](void* arg, tcp_pcb*, uint16_t len) -> err_t {
		auto con = static_cast<TcpConnection*>(arg);
		return (con == nullptr) ? err_t(ERR_OK) : con->internalOnSent(len);
	});

	tcp_recv(tcp, [](void* arg, tcp_pcb* tcp, pbuf* p, err_t err) -> err_t {
		auto con = static_cast<TcpConnection*>(arg);
		//Serial.println("echo_recv!");

		if(con == nullptr) {
			if(p != nullptr) {
				/* Inform TCP that we have taken the data. */
				tcp_recved(tcp, p->tot_len);
				pbuf_free(p);
			}
			closeTcpConnection(tcp);
			return ERR_OK;
		} else {
			return con->internalOnReceive(p, err);
		}
	});

	tcp_err(tcp, [](void* arg, err_t err) {
		auto con = static_cast<TcpConnection*>(arg);
		if(con != nullptr) {
			con->internalOnError(err);
		}
	});

	tcp_poll(tcp, staticOnPoll, 4);

#ifdef NETWORK_DEBUG
	debug_tcp_d("+connection %p", pcb);
#endif
}

void TcpConnection::closeTcpConnection(tcp_pcb* tpcb)
{
	if(tpcb == nullptr) {
		return;
	}

	debug_d("-TCP connection %p", tpcb);

	auto connection = reinterpret_cast<TcpConnection*>(tpcb->callback_arg);

	tcp_arg(tpcb, nullptr);
	tcp_sent(tpcb, nullptr);
	tcp_recv(tpcb, nullptr);
	tcp_err(tpcb, nullptr);
	tcp_poll(tpcb, nullptr, 0);
	tcp_accept(tpcb, nullptr);

	auto err = tcp_close(tpcb);
	if(err != ERR_OK) {
		debug_d("tcp wait close connection");
		/* error closing, try again later in poll */
		tcp_poll(tpcb, staticOnPoll, 4);
		return;
	}

	if(connection != nullptr) {
		connection->onClosed();
	}
}

void TcpConnection::flush()
{
	if(tcp && tcp->state == ESTABLISHED) {
		debug_tcp_ext("flush()");
		tcp_output(tcp);
	}
}

bool TcpConnection::internalConnect(IpAddress addr, uint16_t port, err_t* error)
{
	NetUtils::FixNetworkRouting();
	err_t res = tcp_connect(tcp, addr, port, [](void* arg, tcp_pcb* tcp, err_t err) -> err_t {
		auto con = static_cast<TcpConnection*>(arg);
		if(con == nullptr) {
			debug_d("TCP connect ABORT");
			//closeTcpConnection(tcp);
			tcp_abort(tcp);
			return ERR_ABRT;
		} else {
			return con->internalOnConnected(err);
		}
	});
	debug_d("TCP connect result: %d", res);
	if(error != nullptr) {
		*error = res;
	}
	if(res == ERR_OK) {
		return true;
	}

	debug_tcp_e("connect failed (%d)", res);
	if(tcp->state == CLOSED) {
		freePcb();
	}
	return false;
}

err_t TcpConnection::internalOnConnected(err_t err)
{
	debug_tcp_d("connected: useSSL: %d, Error: %d", useSsl, err);

	if(useSsl && err == ERR_OK) {
		if(ssl == nullptr) {
			debug_tcp_e("SSL disabled: aborting connection");
			return ERR_ABRT;
		}
		if(!ssl->onConnect(tcp)) {
			return ERR_ABRT;
		}
		if(!ssl->isConnected()) {
			return ERR_OK;
		}
	}

	err_t res;
	{
		ScopedCallbackRef scope(*this);
		res = onConnected(err);
	}
	checkSelfFree();
	debug_tcp_ext("<connected");
	return res;
}

bool TcpConnection::enableSsl(const String& hostName)
{
	if(tcp == nullptr) {
		return false;
	}

	if(tcp->state != ESTABLISHED) {
		return false;
	}

	if(!sslCreateSession()) {
		return false;
	}

	ssl->hostName = hostName;

	useSsl = true;
	if(internalOnConnected(ERR_OK) != ERR_OK) {
		useSsl = false;
	}
	return useSsl;
}

err_t TcpConnection::internalOnReceive(pbuf* p, err_t err)
{
	sleep = 0;

	if(err != ERR_OK /*&& err != ERR_CLSD && err != ERR_RST*/) {
		debug_tcp_d("receive ERROR %d", err);
		/* exit and free resources, for unknown reason */
		if(p != nullptr) {
			/* Inform TCP that we have taken the data. */
			tcp_recved(tcp, p->tot_len);
			pbuf_free(p);
		}
		closeTcpConnection(tcp); // detach + tcp_close; pcb is gone after this
		tcp = nullptr;
		{
			ScopedCallbackRef scope(*this);
			onError(err);
		}
		checkSelfFree();
		return err == ERR_ABRT ? ERR_ABRT : ERR_OK;
	}

	//if (tcp != nullptr && tcp->state == ESTABLISHED) // If active
	/* We have taken the data. */
	if(p != nullptr) {
		tcp_recved(tcp, p->tot_len);
	} else {
		debug_tcp_d("receive: pbuf is NULL");
	}

	if(ssl != nullptr && p != nullptr) {
		bool isConnecting = !ssl->isConnected();

		Ssl::InputBuffer input(p);

		pbuf pbufOut = {};
		while(input.available() > 0) {
			uint8_t* output;
			int len = ssl->read(input, output);
			if(len < 0) {
				pbuf_free(p); // close() below defers pcb release; pbuf must be freed now
				close();
				return ERR_ABRT;
			}

			{
				ScopedCallbackRef scope(*this);
				if(isConnecting && ssl->isConnected()) {
					err = onConnected(ERR_OK);
				} else if(len != 0) {
					// Proceed with received decrypted data
					pbufOut.payload = output;
					pbufOut.tot_len = len;
					pbufOut.len = len;
					err = onReceive(&pbufOut);
				}
			}

			if(err < 0 || tcp == nullptr) {
				break;
			}
		}

	} else {
		ScopedCallbackRef scope(*this);
		err = onReceive(p);
	}

	if(p != nullptr) {
		pbuf_free(p);
		checkSelfFree();
	} else if(tcp != nullptr) {
		close(); // May destroy this object
	} else {
		// Connection was closed by onReceive()
		checkSelfFree();
	}

	debug_tcp_ext("<receive");
	return err;
}

err_t TcpConnection::internalOnSent(uint16_t len)
{
	sleep = 0;
	err_t res;
	{
		ScopedCallbackRef scope(*this);
		res = onSent(len);
	}
	checkSelfFree();
	debug_tcp_ext("<sent");
	return res;
}

err_t TcpConnection::staticOnPoll(void* arg, tcp_pcb* tcp)
{
	auto con = static_cast<TcpConnection*>(arg);

	if(con == nullptr) {
		closeTcpConnection(tcp);
		return ERR_OK;
	} else {
		return con->internalOnPoll();
	}
}

err_t TcpConnection::internalOnPoll()
{
	sleep++;
	err_t res;
	{
		ScopedCallbackRef scope(*this);
		res = onPoll();
	}
	checkSelfFree();
	debug_tcp_ext("<poll");
	return res;
}

void TcpConnection::internalOnError(err_t err)
{
	tcp = nullptr; // IMPORTANT. No available connection after error!
	{
		ScopedCallbackRef scope(*this);
		onError(err);
	}
	checkSelfFree();
	debug_tcp_ext("<error");
}

void TcpConnection::internalOnDnsResponse([[maybe_unused]] const char* name, LWIP_IP_ADDR_T* ipaddr, int port)
{
	if(ipaddr != nullptr) {
		IpAddress ip = *ipaddr;
		debug_tcp_d("DNS record found: %s = %s", name, ip.toString().c_str());

		err_t err;
		if(!internalConnect(ip, port, &err) && tcp == nullptr) {
			internalOnError(err);
		}
		return;
	}

#ifdef NETWORK_DEBUG
	debug_tcp_d("DNS record _not_ found: %s", name);
#endif

	// Fire user notifications under ScopedCallbackRef so a re-entry (e.g. the user
	// starting a new connection from onClosed()) does not free us mid-call.
	{
		ScopedCallbackRef scope(*this);
		closeTcpConnection(tcp);
		tcp = nullptr;
		close();
	}
	checkSelfFree();
}
