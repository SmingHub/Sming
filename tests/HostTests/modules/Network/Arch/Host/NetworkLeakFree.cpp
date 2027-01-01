#include <HostTests.h>

#include <Network/TcpConnection.h>
#include <Network/TcpServer.h>
#include <Network/TcpClient.h>
#include <Network/UdpConnection.h>

#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <malloc_count.h>

/*
 * Regression tests for the leak-free contract of TcpConnection, TcpServer,
 * TcpClient and UdpConnection as documented in docs/lwip-raw-api.rst and
 * docs/leak-free-tcp-examples.rst.
 *
 * Each test records the live pcb population from lwIP's internal lists,
 * exercises a code path known to be leak-prone, and asserts that the
 * population returns to its baseline. If AddressSanitizer / LeakSanitizer
 * are enabled (the CI configuration), any heap leaks that escape the pcb
 * accounting are caught at process exit.
 */

namespace
{
class NoRoute
{
public:
	NoRoute() : interfaces(netif_list), defaultInterface(netif_default)
	{
		netif_list = nullptr;
		netif_default = nullptr;
	}

	~NoRoute()
	{
		netif_list = interfaces;
		netif_default = defaultInterface;
	}

private:
	netif* interfaces;
	netif* defaultInterface;
};

class ConnectProbe : public TcpConnection
{
public:
	using TcpConnection::internalOnDnsResponse;
	using TcpConnection::TcpConnection;

	bool hasPcb() const
	{
		return tcp != nullptr;
	}

	bool prepareDns()
	{
		auto pcb = tcp_new();
		if(pcb == nullptr) {
			return false;
		}
		initialize(pcb);
		return true;
	}

	err_t error = ERR_OK;
	unsigned errorCount = 0;
	Delegate<void(err_t)> failed;

protected:
	void onError(err_t err) override
	{
		error = err;
		++errorCount;
		TcpConnection::onError(err);
		if(failed) {
			failed(err);
		}
	}
};

size_t countTcpPcbs()
{
	size_t n = 0;
	for(auto p = tcp_active_pcbs; p != nullptr; p = p->next) {
		++n;
	}
	for(auto p = tcp_bound_pcbs; p != nullptr; p = p->next) {
		++n;
	}
	for(auto p = tcp_tw_pcbs; p != nullptr; p = p->next) {
		++n;
	}
	for(auto p = reinterpret_cast<tcp_pcb*>(tcp_listen_pcbs.pcbs); p != nullptr; p = p->next) {
		++n;
	}
	return n;
}

size_t countUdpPcbs()
{
	size_t n = 0;
	for(auto p = udp_pcbs; p != nullptr; p = p->next) {
		++n;
	}
	return n;
}
} // namespace

class NetworkLeakFreeTest : public TestGroup
{
public:
	NetworkLeakFreeTest() : TestGroup(_F("NetworkLeakFree"))
	{
	}

	void execute() override
	{
		TEST_CASE("UdpConnection: close() is idempotent")
		{
			auto baseline = countUdpPcbs();
			auto udp = new UdpConnection();
			REQUIRE(udp->listen(0));
			REQUIRE_EQ(countUdpPcbs(), baseline + 1);
			udp->close();
			REQUIRE_EQ(countUdpPcbs(), baseline);
			udp->close(); // second close is a no-op; must not crash or double-free
			delete udp;
			REQUIRE_EQ(countUdpPcbs(), baseline);
		}

		TEST_CASE("UdpConnection: destructor after explicit close is safe")
		{
			auto baseline = countUdpPcbs();
			auto udp = new UdpConnection();
			REQUIRE(udp->listen(0));
			REQUIRE_EQ(countUdpPcbs(), baseline + 1);
			udp->close();
			delete udp; // destructor also calls close() — must still net to baseline
			REQUIRE_EQ(countUdpPcbs(), baseline);
		}

		TEST_CASE("TcpServer: listen/shutdown cycle returns pcbs to baseline")
		{
			auto baseline = countTcpPcbs();
			auto server = new TcpServer();
			REQUIRE(server->listen(kTestPort));
			REQUIRE_EQ(countTcpPcbs(), baseline + 1);
			server->shutdown(); // deletes the server; pointer is dangling after
			REQUIRE_EQ(countTcpPcbs(), baseline);
		}

		TEST_CASE("TcpServer: double listen() is refused without destroying the first")
		{
			auto baseline = countTcpPcbs();
			auto server = new TcpServer();
			REQUIRE(server->listen(kTestPort));
			auto afterFirst = countTcpPcbs();
			REQUIRE_EQ(afterFirst, baseline + 1);

			// A second listen() must refuse; the first listener must still be live.
			REQUIRE(!server->listen(kTestPort + 1));
			REQUIRE_EQ(countTcpPcbs(), afterFirst);

			server->shutdown();
			REQUIRE_EQ(countTcpPcbs(), baseline);
		}

		TEST_CASE("TcpServer: bind() failure on in-use port does not leak a pcb")
		{
			auto baseline = countTcpPcbs();

			auto server1 = new TcpServer();
			REQUIRE(server1->listen(kTestPort));
			auto afterFirst = countTcpPcbs();

			// Second server tries the same port -> tcp_bind() fails -> freePcb() must run.
			auto server2 = new TcpServer();
			auto heapBefore = MallocCount::getCurrent();
			bool listening = server2->listen(kTestPort);
			auto heapAfter = MallocCount::getCurrent();
			REQUIRE(!listening);
			REQUIRE_EQ(heapAfter, heapBefore);
			// server2 had no successful listen, so its pcb must already be gone.
			REQUIRE_EQ(countTcpPcbs(), afterFirst);
			delete server2; // no connections, direct delete is legal before shutdown()

			REQUIRE_EQ(countTcpPcbs(), afterFirst);
			server1->shutdown();
			REQUIRE_EQ(countTcpPcbs(), baseline);
		}

		TEST_CASE("TcpConnection: SSL-requested connect with no SSL factory frees the pcb")
		{
			// With SSL disabled on the Host build, Ssl::factory == nullptr, so
			// sslCreateSession() fails. The fix: freePcb() runs before return.
			auto baseline = countTcpPcbs();

			auto conn = new TcpConnection(false); // autoSelfDestruct=false
			bool ok = conn->connect(IpAddress{127, 0, 0, 1}, 1, /*useSsl=*/true);
			REQUIRE(!ok);
			// Without the fix, conn->tcp would still hold the orphan pcb here.
			REQUIRE_EQ(countTcpPcbs(), baseline);

			delete conn;
			REQUIRE_EQ(countTcpPcbs(), baseline);
		}

		TEST_CASE("TcpConnection: immediate IP and hostname connect failures release the pcb")
		{
			for(bool hostname : {false, true}) {
				auto conn = std::make_unique<ConnectProbe>(false);
				auto heapBefore = MallocCount::getCurrent();
				bool connected;
				{
					NoRoute noRoute;
					connected = hostname ? conn->connect(F("192.0.2.1"), kTestPort)
										 : conn->connect(IpAddress{192, 0, 2, 1}, kTestPort);
				}
				auto heapAfter = MallocCount::getCurrent();
				REQUIRE(!connected);
				REQUIRE(!conn->hasPcb());
				REQUIRE_EQ(conn->errorCount, 0U);
				REQUIRE_EQ(heapAfter, heapBefore);
			}
		}

		TEST_CASE("TcpConnection: connect failure after DNS releases the pcb and reports the error")
		{
			auto conn = std::make_unique<ConnectProbe>(false);
			auto heapBefore = MallocCount::getCurrent();
			REQUIRE(conn->prepareDns());
			ip_addr_t addr = IpAddress{192, 0, 2, 1};
			{
				NoRoute noRoute;
				conn->internalOnDnsResponse(_F("connect-failure.test"), &addr, kTestPort);
			}
			auto heapAfter = MallocCount::getCurrent();
			REQUIRE(!conn->hasPcb());
			REQUIRE_EQ(conn->errorCount, 1U);
			REQUIRE_EQ(conn->error, ERR_RTE);
			REQUIRE_EQ(heapAfter, heapBefore);
		}

		TEST_CASE("TcpConnection: DNS connect error handler can close a self-destructing connection")
		{
			auto heapBefore = MallocCount::getCurrent();
			auto conn = new ConnectProbe(true);
			bool destroyed = false;
			bool destroyedInHandler = false;
			bool handlerReturned = false;
			bool destroyedAfterHandler = false;
			unsigned errors = 0;
			err_t error = ERR_OK;
			conn->failed = [&](err_t err) {
				++errors;
				error = err;
				conn->close();
				destroyedInHandler = destroyed;
				handlerReturned = true;
			};
			conn->setDestroyedDelegate([&](TcpConnection&) {
				destroyed = true;
				destroyedAfterHandler = handlerReturned;
			});
			REQUIRE(conn->prepareDns());
			ip_addr_t addr = IpAddress{192, 0, 2, 1};
			{
				NoRoute noRoute;
				conn->internalOnDnsResponse(_F("connect-failure.test"), &addr, kTestPort);
			}
			auto heapAfter = MallocCount::getCurrent();
			REQUIRE_EQ(errors, 1U);
			REQUIRE_EQ(error, ERR_RTE);
			REQUIRE(!destroyedInHandler);
			REQUIRE(destroyedAfterHandler);
			REQUIRE_EQ(heapAfter, heapBefore);
		}

		TEST_CASE("Repeated UdpConnection create/destroy does not leak pcbs")
		{
			auto baseline = countUdpPcbs();
			for(int i = 0; i < 50; ++i) {
				auto u = new UdpConnection();
				REQUIRE(u->listen(0));
				u->close();
				delete u;
			}
			REQUIRE_EQ(countUdpPcbs(), baseline);
		}

		TEST_CASE("Repeated TcpServer listen/shutdown does not leak pcbs")
		{
			auto baseline = countTcpPcbs();
			for(int i = 0; i < 20; ++i) {
				auto server = new TcpServer();
				// Use a distinct port each iteration to avoid bind reuse quirks.
				if(server->listen(kTestPort + 100 + i)) {
					server->shutdown();
				} else {
					delete server;
				}
			}
			REQUIRE_EQ(countTcpPcbs(), baseline);
		}

		TEST_CASE("TcpServer: shutdown called before listen is a safe no-op")
		{
			auto baseline = countTcpPcbs();
			auto server = new TcpServer();
			server->shutdown(); // no listener, no connections — deletes self immediately
			REQUIRE_EQ(countTcpPcbs(), baseline);
		}
	}

private:
	// Tests run offline (no WifiStation needed) on a local lwIP instance.
	// Use a port range unlikely to clash with any Sming internal services.
	static constexpr int kTestPort = 19876;
};

void REGISTER_TEST(NetworkLeakFree)
{
	registerGroup<NetworkLeakFreeTest>();
}
