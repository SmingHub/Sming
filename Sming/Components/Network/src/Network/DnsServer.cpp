/* This file is part of Sming Framework Project
 * Created 2015 by Skurydin Alexey
 * http://github.com/SmingHub/Sming
 * This file is provided under the LGPL v3 license.
 *
 * DnsServer.cpp
 *
 * File Author: https://github.com/patrickjahns
 *
 * The code is a port of the following projects
 * https://github.com/israellot/esp-ginx/tree/master/app/dns
 * https://github.com/esp8266/Arduino/tree/master/libraries/DNSServer
 *
 * Created on March 4, 2016
 *
 ****/

#include "DnsServer.h"
#include <lwip_includes.h>
#include <debug_progmem.h>

#define MAX_ANSWER_LENGTH 16

namespace
{
void downcaseAndRemoveWwwPrefix(String& domainName)
{
	domainName.toLowerCase();
	if(domainName.startsWith(_F("www."))) {
		domainName.remove(0, 4);
	}
}

bool getDomainNameWithoutWwwPrefix(const char* buffer, size_t buflen, String& domainName, size_t& questionEnd)
{
	size_t srcpos = 12;
	if(buflen < 13 || buffer[srcpos] == 0) {
		return false;
	}

	String name;
	name.reserve(buflen - 12);
	while(srcpos < buflen) {
		uint8_t labelLength = uint8_t(buffer[srcpos++]);
		if(labelLength == 0) {
			downcaseAndRemoveWwwPrefix(name);
			domainName = name;
			questionEnd = srcpos;
			return true;
		}
		if((labelLength & 0xc0) != 0 || labelLength > 63 || srcpos > buflen || labelLength > buflen - srcpos) {
			return false;
		}
		name.concat(&buffer[srcpos], labelLength);
		srcpos += labelLength;
		if(srcpos >= buflen) {
			return false;
		}
		name += '.';
	}

	return false;
}

bool requestIncludesOnlyOneQuestion(const DnsHeader& dnsHeader)
{
	return ntohs(dnsHeader.QDCount) == 1 && ntohs(dnsHeader.ANCount) == 0 && ntohs(dnsHeader.NSCount) == 0 &&
		   ntohs(dnsHeader.ARCount) == 0;
}

uint16_t getDnsFlags(const DnsHeader& dnsHeader)
{
	return ntohs(dnsHeader.Flags);
}

uint16_t makeResponseFlags(uint16_t requestFlags, DnsReplyCode replyCode)
{
	uint16_t responseFlags = 0x8000;		// QR
	responseFlags |= 0x0400;				// AA
	responseFlags |= requestFlags & 0x0100; // RD
	responseFlags |= uint16_t(replyCode) & 0xf;
	return htons(responseFlags);
}

} // namespace

bool DnsServer::start(uint16_t port, const String& domainName, const IpAddress& resolvedIP)
{
	this->port = port;
	this->domainName = domainName;
	this->resolvedIP = resolvedIP;
	downcaseAndRemoveWwwPrefix(this->domainName);
	return listen(this->port) == 1;
}

void DnsServer::onReceive(pbuf* buf, IpAddress remoteIP, uint16_t remotePort)
{
	debug_d("DNS REQ from %s:%d", remoteIP.toString().c_str(), remotePort);

	if(buf == nullptr || buf->tot_len == 0 || buf->tot_len > MAX_DNS_PACKET_LENGTH) {
		return;
	}

	if(maxRequestsPerSecond != 0) {
		uint32_t now = millis();
		uint32_t elapsed = now - requestWindowStart;
		if(elapsed >= 1000) {
			requestWindowStart = now;
			requestCount = 0;
		}
		if(requestCount >= maxRequestsPerSecond) {
			return;
		}
		++requestCount;
	}

	// Allocated buffer with additional room for answer
	char* buffer = new char[buf->tot_len + MAX_ANSWER_LENGTH];
	if(buffer == nullptr) {
		return;
	}

	unsigned requestLen = pbuf_copy_partial(buf, buffer, buf->tot_len, 0);

	debug_hex(DBG, "< DNS", buffer, requestLen);

	auto responseLen = processQuestion(buffer, requestLen);
	if(responseLen != 0) {
		debug_hex(DBG, "> DNS", buffer, responseLen);
		sendTo(remoteIP, remotePort, buffer, responseLen);
	}

	delete[] buffer;
}

size_t DnsServer::processQuestion(char* buffer, size_t requestLen)
{
	if(requestLen < sizeof(DnsHeader)) {
		debug_w("DNS ignoring, request too short");
		return 0;
	}
	if(requestLen > MAX_DNS_PACKET_LENGTH) {
		debug_w("DNS ignoring, request too long");
		return 0;
	}

	DnsHeader dnsHeader;
	memcpy(&dnsHeader, buffer, sizeof(dnsHeader));
	uint16_t flags = getDnsFlags(dnsHeader);
	if(((flags >> 15) & 1) != DNS_QR_QUERY) {
		debug_d("DNS ignoring, not QUERY");
		return 0;
	}

	String parsedDomainName;
	size_t questionEnd = 0;
	if(!getDomainNameWithoutWwwPrefix(buffer, requestLen, parsedDomainName, questionEnd) || questionEnd > requestLen ||
	   questionEnd + 4 > requestLen) {
		debug_w("DNS ignoring, malformed question");
		dnsHeader.Flags = makeResponseFlags(flags, DnsReplyCode::FormError);
		dnsHeader.QDCount = htons(0);
		dnsHeader.ANCount = htons(0);
		dnsHeader.NSCount = htons(0);
		dnsHeader.ARCount = htons(0);
		memcpy(buffer, &dnsHeader, sizeof(dnsHeader));
		return sizeof(DnsHeader);
	}

	uint16_t questionType = (uint16_t(uint8_t(buffer[questionEnd])) << 8) | uint16_t(uint8_t(buffer[questionEnd + 1]));
	uint16_t questionClass =
		(uint16_t(uint8_t(buffer[questionEnd + 2])) << 8) | uint16_t(uint8_t(buffer[questionEnd + 3]));
	debug_d("DNS REQ for %s", parsedDomainName.c_str());

	uint16_t opcode = (flags >> 11) & 0xf;
	if(opcode == DNS_OPCODE_QUERY && questionType == 1 && questionClass == 1 &&
	   requestIncludesOnlyOneQuestion(dnsHeader) && (domainName == "*" || domainName == parsedDomainName)) {
		dnsHeader.Flags = makeResponseFlags(flags, DnsReplyCode::NoError);
		dnsHeader.ANCount = htons(1);
		memcpy(buffer, &dnsHeader, sizeof(dnsHeader));
		auto response = &buffer[requestLen];
		// Set a pointer to the domain name in the question section
		response[0] = 0xC0;
		response[1] = 0x0C;

		// Type: "Host Address"
		response[2] = 0x00;
		response[3] = 0x01;

		// Set the response class to IN
		response[4] = 0x00;
		response[5] = 0x01;

		// TTL (network byte order)
		response[6] = ttl >> 24;
		response[7] = ttl >> 16;
		response[8] = ttl >> 8;
		response[9] = ttl;

		// RDATA length
		response[10] = 0x00;
		response[11] = 0x04; //4 byte IP address

		// The IP address
		response[12] = resolvedIP[0];
		response[13] = resolvedIP[1];
		response[14] = resolvedIP[2];
		response[15] = resolvedIP[3];

		return requestLen + 16;
	}

	dnsHeader.Flags = makeResponseFlags(flags, errorReplyCode);
	dnsHeader.QDCount = htons(0);
	dnsHeader.ANCount = htons(0);
	dnsHeader.NSCount = htons(0);
	dnsHeader.ARCount = htons(0);
	memcpy(buffer, &dnsHeader, sizeof(dnsHeader));
	return sizeof(DnsHeader);
}
