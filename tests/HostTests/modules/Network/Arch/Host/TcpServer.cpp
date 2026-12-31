#include <HostTests.h>

#include <Network/TcpClient.h>
#include <Network/TcpServer.h>
#include <Platform/Station.h>

/*
 * A server connection which closes itself from within an LWIP callback
 * (here `TcpClient::onSent()` via `closeAfterSent`) must not be destroyed
 * until that callback has returned.
 * Without this, the connection object is accessed after it's been freed,
 * which AddressSanitizer reports as heap-use-after-free.
 */
class TcpServerTest : public TestGroup
{
public:
	TcpServerTest() : TestGroup(_F("TcpServer"))
	{
	}

	void execute() override
	{
		if(!WifiStation.isConnected()) {
			Serial.println("No network, skipping tests");
			return;
		}

		constexpr int port = 9877;

		server = new TcpServer([](TcpClient& connection, char*, int) -> bool {
			// Reply and close the connection once the reply has been acknowledged
			return connection.sendString(F("bye\r\n"), true);
		});
		server->listen(port);

		client.setReceiveDelegate(
			[this](TcpClient&, char* data, int size) -> bool { return reply.concat(data, size); });
		client.setCompleteDelegate([this](TcpClient&, bool) {
			// Give the server time to process the close
			timer.initializeMs<500>([this]() { checkResult(); });
			timer.startOnce();
		});

		TEST_CASE("Server connection closes after sending")
		{
			client.connect(WifiStation.getIP(), port);
			client.sendString(F("hello\r\n"));
			pending();
		}
	}

	void checkResult()
	{
		REQUIRE_EQ(reply, F("bye\r\n"));
		REQUIRE_EQ(server->getConnections().count(), 0U);
		server->shutdown();
		server = nullptr;
		complete();
	}

private:
	TcpServer* server{nullptr};
	TcpClient client{false};
	String reply;
	Timer timer;
};

void REGISTER_TEST(TcpServer)
{
	registerGroup<TcpServerTest>();
}
