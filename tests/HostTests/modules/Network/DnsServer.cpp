#include <HostTests.h>

#include <Network/DnsServer.h>
#include <memory>

namespace
{
class TestDnsServer : public DnsServer
{
public:
	using DnsServer::processQuestion;
};

// Query for 'example.com', type A, class IN
const uint8_t dnsQueryA[]{
	0x12, 0x34, 0x01, 0x00,											 // ID, flags (RD)
	0x00, 0x01, 0x00, 0x00,											 // QDCount = 1, ANCount = 0
	0x00, 0x00, 0x00, 0x00,											 // NSCount = 0, ARCount = 0
	7,	'e',  'x',  'a',  'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, // QNAME
	0x00, 0x01, 0x00, 0x01,											 // QTYPE = A, QCLASS = IN
};

} // namespace

class DnsServerTest : public TestGroup
{
public:
	DnsServerTest() : TestGroup(_F("DnsServer"))
	{
	}

	void execute() override
	{
		TestDnsServer server;
		server.start(5353, "*", IpAddress(192, 168, 4, 1));

		TEST_CASE("Answer TTL is sent in network byte order")
		{
			checkTtl(server, 60);
			server.setTTL(3600);
			checkTtl(server, 3600);
			server.setTTL(0x12345678);
			checkTtl(server, 0x12345678);
		}

		TEST_CASE("Short request is ignored")
		{
			for(size_t len = 0; len < 12; ++len) {
				std::unique_ptr<char[]> buffer(new char[len + 1]);
				memcpy(buffer.get(), dnsQueryA, len);
				REQUIRE_EQ(server.processQuestion(buffer.get(), len), 0U);
			}
		}

		server.stop();

		TEST_CASE("Error replies have no records")
		{
			TestDnsServer otherServer;
			otherServer.start(5353, "sming.local", IpAddress(192, 168, 4, 1));

			uint8_t buffer[sizeof(dnsQueryA) + 16];
			memcpy(buffer, dnsQueryA, sizeof(dnsQueryA));
			buffer[11] = 1; // ARCount = 1 (e.g. EDNS)
			auto responseLength = otherServer.processQuestion(reinterpret_cast<char*>(buffer), sizeof(dnsQueryA));
			REQUIRE_EQ(responseLength, 12U);
			for(unsigned i = 4; i < 12; ++i) {
				REQUIRE_EQ(buffer[i], 0);
			}

			// Label length beyond end of request
			memcpy(buffer, dnsQueryA, sizeof(dnsQueryA));
			buffer[12] = 0xff;
			responseLength = otherServer.processQuestion(reinterpret_cast<char*>(buffer), sizeof(dnsQueryA));
			REQUIRE_EQ(responseLength, 12U);

			otherServer.stop();
		}

		TEST_CASE("Oversized and unsupported queries are rejected")
		{
			uint8_t buffer[MAX_DNS_PACKET_LENGTH + 16];
			memcpy(buffer, dnsQueryA, sizeof(dnsQueryA));
			REQUIRE_EQ(server.processQuestion(reinterpret_cast<char*>(buffer), MAX_DNS_PACKET_LENGTH + 1), 0U);

			memcpy(buffer, dnsQueryA, sizeof(dnsQueryA));
			buffer[25] = 0x00;
			buffer[26] = 0x1c; // AAAA
			REQUIRE_EQ(server.processQuestion(reinterpret_cast<char*>(buffer), sizeof(dnsQueryA)), 12U);

			memcpy(buffer, dnsQueryA, sizeof(dnsQueryA));
			buffer[27] = 0x00;
			buffer[28] = 0x02; // CH
			REQUIRE_EQ(server.processQuestion(reinterpret_cast<char*>(buffer), sizeof(dnsQueryA)), 12U);
		}
	}

	void checkTtl(TestDnsServer& server, uint32_t expectedTtl)
	{
		constexpr size_t queryLength = sizeof(dnsQueryA);
		uint8_t buffer[queryLength + 16];
		memcpy(buffer, dnsQueryA, queryLength);

		auto responseLength = server.processQuestion(reinterpret_cast<char*>(buffer), queryLength);
		REQUIRE_EQ(responseLength, queryLength + 16);

		const uint8_t* answer = &buffer[queryLength];
		uint32_t ttl = (answer[6] << 24) | (answer[7] << 16) | (answer[8] << 8) | answer[9];
		REQUIRE_EQ(ttl, expectedTtl);

		// RDATA is the configured address
		REQUIRE_EQ(IpAddress(answer[12], answer[13], answer[14], answer[15]), IpAddress(192, 168, 4, 1));
	}
};

void REGISTER_TEST(DnsServer)
{
	registerGroup<DnsServerTest>();
}
