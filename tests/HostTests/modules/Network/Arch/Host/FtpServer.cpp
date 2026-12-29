#include <HostTests.h>

#include <Network/FtpServer.h>
#include <Network/TcpClient.h>
#include <Network/TcpServer.h>
#include <Platform/Station.h>
#include <FileSystem.h>
#include <vector>

namespace
{
DEFINE_FSTR(readOnlyFile, "ftp-readonly.txt")
DEFINE_FSTR(writableFile, "ftp-writable.txt")
DEFINE_FSTR(bigFile, "ftp-big.bin")
constexpr uint16_t ftpPort{2121};
constexpr uint16_t dataPort{9878};
constexpr size_t bigFileSize{16384};
} // namespace

class FtpServerTest : public TestGroup
{
public:
	FtpServerTest() : TestGroup(_F("FtpServer"))
	{
	}

	void execute() override
	{
		if(!WifiStation.isConnected()) {
			Serial.println("No network, skipping tests");
			return;
		}

		// Other tests may have mounted a read-only filesystem
		fileFreeFileSystem();
		REQUIRE(spiffs_mount());

		REQUIRE(fileSetContent(readOnlyFile, F("read only")) > 0);
		REQUIRE_EQ(fileSetAttr(readOnlyFile, FileAttribute::ReadOnly), FS_OK);
		REQUIRE(fileSetContent(writableFile, F("writable")) > 0);
		{
			// Large enough that the transfer is still running when the control connection closes
			// Patterned content, so lost or repeated data is detected
			String block;
			block.setLength(1024);
			auto file = fileOpen(bigFile, File::CreateNewAlways | File::WriteOnly);
			for(unsigned i = 0; i < bigFileSize / 1024; ++i) {
				for(unsigned j = 0; j < block.length(); ++j) {
					block[j] = 'A' + (i + j % 23) % 26;
				}
				REQUIRE_EQ(fileWrite(file, block.c_str(), block.length()), int(block.length()));
			}
			fileClose(file);
		}

		ftp = new FtpServer;
		ftp->listen(ftpPort);
		ftp->addUser("admin", "secret", IFS::UserRole::Admin);

		dataServer = new TcpServer([this](TcpClient&, char* data, int size) -> bool {
			if(steps[stepIndex].command.startsWith("RETR")) {
				return retrieved.concat(data, size);
			}
			return listing.concat(data, size);
		});
		dataServer->listen(dataPort);

		auto ip = WifiStation.getIP();
		String port = portCommand(ip, dataPort);
		IpAddress otherIp(ip[0], ip[1], ip[2], ip[3] ^ 1);

		// Each step is sent as a single TCP segment, followed by the replies expected
		steps = {
			{nullptr, {F("220 Welcome to Sming FTP")}},
			// Several commands in one segment
			{F("NOOP\r\nSYST\r\n"), {F("200 OK"), F("215 Windows_NT: Sming Framework")}},
			{F("USER admin\r\nPASS secret\r\n"), {F("331 OK"), F("230 OK")}},
			// Exactly one reply for a refused command
			{String(F("DELE ")) + readOnlyFile + "\r\nNOOP\r\n", {F("550 ReadOnly"), F("200 OK")}},
			{port, {F("200 OK")}},
			{F("LIST\r\n"), {F("150 Connecting"), F("226 Transfer Complete.")}},
			// Larger than the send buffer, must arrive complete
			{String(F("RETR ")) + bigFile + "\r\n", {F("150 Connecting"), F("226 Transfer Complete.")}, false, true},
			// Data connections may only go back to the client, to a non-privileged port
			{portCommand(otherIp, dataPort), {F("504 Address not permitted")}},
			{portCommand(ip, 21), {F("504 Address not permitted")}},
			{F("PORT 1,2,3\r\nPORT 256,1,1,1,1,1\r\nPORT 1,2,3,4,5,6x\r\n"),
			 {F("501 Invalid arguments"), F("501 Invalid arguments"), F("501 Invalid arguments")}},
			{port, {F("200 OK")}},
			// Only one transfer at a time
			{F("NLST\r\nNLST\r\n"),
			 {F("150 Connecting"), F("425 Data connection already open"), F("226 Transfer Complete.")}},
			// Nothing is listening on the data port, so no transfer may be reported
			{portCommand(ip, dataPort - 1), {F("200 OK")}},
			{F("LIST\r\n"), {F("150 Connecting"), F("425 Unable to open data connection")}},
			{port, {F("200 OK")}},
			// Refused upload must not truncate the file
			{String(F("RETR ")) + bigFile + "\r\nSTOR " + bigFile + "\r\n",
			 {F("150 Connecting"), F("425 Data connection already open"), F("226 Transfer Complete.")}},
			// Control connection goes away while a transfer is starting
			{String(F("RETR ")) + bigFile + "\r\nQUIT\r\n", {F("150 Connecting"), F("221 OK")}, true},
		};

		ctrl.setReceiveDelegate([this](TcpClient&, char* data, int size) -> bool {
			replies.concat(data, size);
			return true;
		});
		ctrl.connect(ip, ftpPort);

		TEST_CASE("FTP session")
		{
			timer.initializeMs<50>([this]() { poll(); });
			timer.start();
			pending();
		}
	}

	void poll()
	{
		++ticks;

		// Collect complete reply lines
		int pos;
		while((pos = replies.indexOf("\r\n")) >= 0) {
			lines.push_back(replies.substring(0, pos));
			replies.remove(0, pos + 2);
		}

		auto& step = steps[stepIndex];
		if(!stepSent) {
			if(step.command) {
				ctrl.sendString(step.command);
			}
			stepSent = true;
			expectedLines += step.replies.size();
			return;
		}

		// Allow time for unexpected additional replies
		if(lines.size() < expectedLines && ticks < 100) {
			return;
		}
		if(ticks < 10) {
			return;
		}
		// Give the server time to tear down both connections
		if(step.closeControl && ticks < 40) {
			return;
		}

		Serial << _F("Step ") << stepIndex << ": " << step.command << endl;
		for(unsigned i = 0; i < step.replies.size(); ++i) {
			unsigned lineIndex = expectedLines - step.replies.size() + i;
			String line = (lineIndex < lines.size()) ? lines[lineIndex] : nullptr;
			REQUIRE_EQ(line, step.replies[i]);
		}
		REQUIRE_EQ(lines.size(), expectedLines);

		if(step.checkDownload) {
			REQUIRE_EQ(retrieved.length(), bigFileSize);
			REQUIRE(retrieved == fileGetContent(bigFile));
		}

		if(step.closeControl) {
			Serial << _F("Retrieved ") << retrieved.length() << endl;
			REQUIRE_EQ(ftp->getConnections().count(), 0U);
			REQUIRE_EQ(fileGetContent(bigFile).length(), bigFileSize);
		}

		ticks = 0;
		stepSent = false;
		++stepIndex;
		if(stepIndex < steps.size()) {
			return;
		}

		timer.stop();
		checkListing();
		shutdown();
	}

	void checkListing()
	{
		Serial << _F("Listing:") << endl << listing << endl;
		REQUIRE(findEntry(readOnlyFile).startsWith("-r-"));
		REQUIRE(findEntry(writableFile).startsWith("-rw"));
	}

	static String portCommand(IpAddress ip, uint16_t port)
	{
		String s = F("PORT ");
		for(unsigned i = 0; i < 4; ++i) {
			s += ip[i];
			s += ',';
		}
		s += port >> 8;
		s += ',';
		s += port & 0xff;
		s += "\r\n";
		return s;
	}

	String findEntry(const String& name)
	{
		int end = listing.indexOf(String(' ') + name + "\r\n");
		if(end < 0) {
			return nullptr;
		}
		int start = listing.lastIndexOf('\n', end);
		return listing.substring(start + 1, end);
	}

	void shutdown()
	{
		ctrl.close();
		ftp->shutdown();
		ftp = nullptr;
		dataServer->shutdown();
		dataServer = nullptr;
		fileSetAttr(readOnlyFile, FileAttributes{});
		fileDelete(readOnlyFile);
		fileDelete(writableFile);
		fileDelete(bigFile);
		complete();
	}

private:
	struct Step {
		String command;
		std::vector<String> replies;
		bool closeControl{false};
		bool checkDownload{false};
	};

	FtpServer* ftp{nullptr};
	TcpServer* dataServer{nullptr};
	TcpClient ctrl{false};
	std::vector<Step> steps;
	unsigned stepIndex{0};
	bool stepSent{false};
	unsigned expectedLines{0};
	unsigned ticks{0};
	String replies;
	std::vector<String> lines;
	String listing;
	String retrieved;
	Timer timer;
};

void REGISTER_TEST(FtpServer)
{
	registerGroup<FtpServerTest>();
}
