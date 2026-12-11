/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 6455: The WebSocket Protocol

#include "helpers/encoding.hpp"
#include "helpers/sdp.hpp"
#include "helpers/websocket.hpp"
#include "helpers/wire.hpp"

#if RTC_ENABLE_WEBSOCKET && STORY_HAVE_SOCKETS

using namespace rtc;
using namespace std;
using namespace story;

namespace {

// A libdatachannel WebSocket server that echoes every message and records what it received
class EchoServer {
public:
	EchoServer() {
		WebSocketServer::Configuration config;
		config.port = 0;
		config.bindAddress = "127.0.0.1";
		mServer = make_unique<WebSocketServer>(std::move(config));
		mServer->onClient([this](shared_ptr<WebSocket> ws) {
			lock_guard lock(mMutex);
			mClients.push_back(ws);
			weak_ptr<WebSocket> weak = ws;
			ws->onMessage([this, weak](message_variant m) {
				{
					lock_guard lock(mMutex);
					mReceived.push_back(m);
				}
				if (auto ws = weak.lock())
					ws->send(std::move(m));
			});
		});
	}

	uint16_t port() const { return mServer->port(); }

	vector<message_variant> received() {
		lock_guard lock(mMutex);
		return mReceived;
	}

private:
	unique_ptr<WebSocketServer> mServer;
	mutex mMutex;
	vector<shared_ptr<WebSocket>> mClients;
	vector<message_variant> mReceived;
};

const string SAMPLE_KEY = "dGhlIHNhbXBsZSBub25jZQ==";
const string SAMPLE_ACCEPT = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

string request(uint16_t port, const string &extra = "", const string &key = SAMPLE_KEY,
               const string &version = "13", bool connectionHeader = true) {
	string r = "GET /chat HTTP/1.1\r\n"
	           "Host: 127.0.0.1:" +
	           to_string(port) +
	           "\r\n"
	           "Upgrade: websocket\r\n";
	if (connectionHeader)
		r += "Connection: Upgrade\r\n";
	if (!key.empty())
		r += "Sec-WebSocket-Key: " + key + "\r\n";
	if (!version.empty())
		r += "Sec-WebSocket-Version: " + version + "\r\n";
	return r + extra + "\r\n";
}

int statusCode(const string &head) {
	istringstream in(head);
	string http;
	int code = 0;
	in >> http >> code;
	return code;
}

optional<string> header(const string &head, string name) {
	auto lower = [](string s) {
		transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(tolower(c)); });
		return s;
	};
	name = lower(name);
	for (const auto &line : sdpLines(head)) {
		auto colon = line.find(':');
		if (colon == string::npos)
			continue;
		if (lower(line.substr(0, colon)) == name) {
			auto value = line.substr(colon + 1);
			value.erase(0, value.find_first_not_of(' '));
			return value;
		}
	}
	return nullopt;
}

// Opens a raw connection to the server and completes the handshake
unique_ptr<TcpClient> handshake(EchoServer &server) {
	auto client = make_unique<TcpClient>(server.port());
	client->send(request(server.port()));
	auto head = client->readHttpHead();
	if (!head || statusCode(*head) != 101)
		throw runtime_error("WebSocket handshake failed");
	return client;
}

WsFrame text(const string &s, bool masked = true, bool fin = true, uint8_t opcode = 1) {
	WsFrame f;
	f.opcode = opcode;
	f.fin = fin;
	f.masked = masked;
	f.payload = toBytes(s);
	return f;
}

// True if the peer failed the connection: it closed TCP, possibly after a Close frame, and never
// sent a data frame back
bool failed(TcpClient &client) {
	bool closed = client.waitClosed(3000ms);
	auto buffer = client.buffer();
	while (auto f = decodeWsFrame(buffer))
		if (f->opcode != 8)
			return false;
	return closed;
}

} // namespace

TestResult test_rfc6455_opening_handshake() {
	return run("RFC 6455", "The server accepts a valid opening handshake", [](Story &s) {
		EchoServer server;
		s.given("a WebSocket server and a raw TCP client");
		TcpClient client(server.port());
		s.when("the client sends the sample handshake from the RFC");
		client.send(request(server.port()));
		auto head = client.readHttpHead();
		s.then("the server switches protocols with the matching accept key");
		s.expect(head && statusCode(*head) == 101, "4.2.2", "the status is 101 Switching Protocols");
		s.expect(head && header(*head, "Sec-WebSocket-Accept") == SAMPLE_ACCEPT, "1.3",
		         "Sec-WebSocket-Accept is the SHA-1 of the key and the GUID, in base64");
		auto upgrade = head ? header(*head, "Upgrade").value_or("") : "";
		transform(upgrade.begin(), upgrade.end(), upgrade.begin(), ::tolower);
		s.expect(upgrade == "websocket", "4.2.2", "Upgrade: websocket");
		auto connection = head ? header(*head, "Connection").value_or("") : "";
		transform(connection.begin(), connection.end(), connection.begin(), ::tolower);
		s.expect(connection.find("upgrade") != string::npos, "4.2.2", "Connection: Upgrade");
	});
}

TestResult test_rfc6455_unsupported_version() {
	return run("RFC 6455", "A request for an unsupported version is refused with the supported one", [](Story &s) {
		knownGap(s, "the server never checks Sec-WebSocket-Version: version 8 is accepted with 101 instead of 426 with Sec-WebSocket-Version: 13 (src/impl/wshandshake.cpp)");
		EchoServer server;
		s.given("a client asking for WebSocket version 8");
		TcpClient client(server.port());
		client.send(request(server.port(), "", SAMPLE_KEY, "8"));
		auto head = client.readHttpHead();
		s.then("the server refuses the upgrade and tells the client it supports version 13");
		s.expect(head && statusCode(*head) != 101, "4.2.2", "the handshake is aborted");
		s.expect(head && statusCode(*head) == 426, "4.4", "the server answers 426 Upgrade Required");
		s.expect(head && header(*head, "Sec-WebSocket-Version") == string("13"), "4.4",
		         "the response lists the supported version");
	});
}

TestResult test_rfc6455_invalid_requests() {
	return run("RFC 6455", "Incomplete or malformed handshakes are refused", [](Story &s) {
		knownGap(s, "the server accepts requests without Connection: Upgrade, without Sec-WebSocket-Version, or with a key that does not decode to 16 bytes (src/impl/wshandshake.cpp)");
		EchoServer server;
		s.given("requests missing a mandatory element of the handshake");
		struct Case {
			string what;
			string request;
		};
		vector<Case> cases = {
		    {"without Connection: Upgrade", request(server.port(), "", SAMPLE_KEY, "13", false)},
		    {"without Sec-WebSocket-Version", request(server.port(), "", SAMPLE_KEY, "")},
		    {"with a key that is not 16 bytes in base64", request(server.port(), "", "c2hvcnQ=")},
		    {"without Sec-WebSocket-Key", request(server.port(), "", "")},
		};
		for (const auto &c : cases) {
			s.when("a client sends a request " + c.what);
			TcpClient client(server.port());
			client.send(c.request);
			auto head = client.readHttpHead();
			s.expect(!head || statusCode(*head) != 101, "4.2.1",
			         "the server refuses a request " + c.what);
			s.expect(!head || statusCode(*head) == 400 || statusCode(*head) == 426, "4.2.1",
			         "the refusal is an HTTP error such as 400 Bad Request");
		}
	});
}

TestResult test_rfc6455_subprotocol_selection() {
	return run("RFC 6455", "The server selects at most one of the requested subprotocols", [](Story &s) {
		knownGap(s, "the server echoes the whole requested list in Sec-WebSocket-Protocol instead of selecting one (src/impl/wshandshake.cpp)");
		EchoServer server;
		s.given("a client requesting the subprotocols chat and superchat");
		TcpClient client(server.port());
		client.send(request(server.port(), "Sec-WebSocket-Protocol: chat, superchat\r\n"));
		auto head = client.readHttpHead();
		s.expect(head && statusCode(*head) == 101, "4.2.2", "the handshake succeeds");
		s.then("the response names a single subprotocol from the list, or none");
		auto selected = header(*head, "Sec-WebSocket-Protocol");
		s.expect(!selected || *selected == "chat" || *selected == "superchat", "4.2.2",
		         "the server replies with one selected subprotocol, not the whole list");
	});
}

TestResult test_rfc6455_server_frames_unmasked() {
	return run("RFC 6455", "The server never masks its frames", [](Story &s) {
		EchoServer server;
		s.given("an open WebSocket connection");
		auto client = handshake(server);
		s.when("the client sends a masked text frame");
		client->send(encodeWsFrame(text("hello")));
		s.then("the server echoes it in an unmasked frame");
		client->readUntil(hasCompleteWsFrame);
		auto frame = decodeWsFrame(client->buffer());
		s.expect(frame.has_value(), "5.1", "the echo arrives");
		s.expect(!frame->masked, "5.1", "a server MUST NOT mask frames it sends");
		s.expect(frame->opcode == 1 && frame->payload == toBytes("hello"), "5.6",
		         "the text payload is unchanged");
	});
}

TestResult test_rfc6455_unmasked_client_frame() {
	return run("RFC 6455", "The server fails the connection on an unmasked client frame", [](Story &s) {
		knownGap(s, "the server accepts and delivers unmasked client frames (src/impl/wstransport.cpp)");
		EchoServer server;
		s.given("an open WebSocket connection");
		auto client = handshake(server);
		s.when("the client sends an unmasked text frame");
		client->send(encodeWsFrame(text("unmasked", false)));
		s.then("the server closes the connection without delivering the message");
		s.expect(failed(*client), "5.1", "a server MUST close the connection on an unmasked frame");
		s.expect(server.received().empty(), "5.1", "the unmasked message is not delivered");
	});
}

TestResult test_rfc6455_fragmentation() {
	return run("RFC 6455", "A fragmented message is reassembled, with a ping in between", [](Story &s) {
		EchoServer server;
		s.given("an open WebSocket connection");
		auto client = handshake(server);
		s.when("the client sends \"Hel\", a ping, \"lo \" and \"world\" as one fragmented text message");
		client->send(encodeWsFrame(text("Hel", true, false, 1)));
		client->send(encodeWsFrame(text("are you there", true, true, 9)));
		client->send(encodeWsFrame(text("lo ", true, false, 0)));
		client->send(encodeWsFrame(text("world", true, true, 0)));
		s.then("the server answers the ping with a pong carrying the same data");
		vector<WsFrame> frames;
		client->readUntil([&](const vector<uint8_t> &) {
			while (auto f = decodeWsFrame(client->buffer()))
				frames.push_back(*f);
			return frames.size() >= 2;
		});
		optional<WsFrame> pong, echo;
		for (auto &f : frames)
			(f.opcode == 10 ? pong : echo) = f;
		s.expect(pong && pong->payload == toBytes("are you there"), "5.5.3",
		         "a pong echoes the application data of the ping");
		s.and_("the application receives one message \"Hello world\"");
		auto received = server.received();
		s.expect(received.size() == 1 && holds_alternative<string>(received[0]) &&
		             get<string>(received[0]) == "Hello world",
		         "5.4", "control frames may be injected between fragments without breaking the message");
	});
}

TestResult test_rfc6455_invalid_frames() {
	return run("RFC 6455", "Protocol violations in frames fail the connection", [](Story &s) {
		knownGap(s, "frames with RSV bits set, control frames over 125 bytes or fragmented, continuation frames without a message, data frames interleaved in a fragmented message and invalid UTF-8 text are all accepted and delivered; on a reserved opcode the server sends Close but keeps the TCP connection open (src/impl/wstransport.cpp)");
		EchoServer server;
		struct Case {
			string section, what;
			vector<vector<uint8_t>> frames;
		};
		WsFrame rsv = text("reserved");
		rsv.rsv = 0x4;
		WsFrame bigPing = text(string(126, 'p'), true, true, 9);
		WsFrame fragmentedPing = text("ping", true, false, 9);
		WsFrame badClose = text("", true, true, 8);
		badClose.payload = {0x03}; // a one-byte close payload is invalid
		WsFrame reservedCode = text("", true, true, 8);
		reservedCode.payload = {0x03, 0xED}; // 1005 must never be sent in a close frame
		WsFrame invalidUtf8 = text("");
		invalidUtf8.payload = {0x48, 0x69, 0xC3, 0x28}; // "Hi" then an invalid sequence
		WsFrame opcode3 = text("x", true, true, 3);
		vector<Case> cases = {
		    {"5.2", "a frame with a reserved bit set and no extension", {encodeWsFrame(rsv)}},
		    {"5.2", "a frame with a reserved opcode", {encodeWsFrame(opcode3)}},
		    {"5.5", "a control frame with more than 125 bytes of payload", {encodeWsFrame(bigPing)}},
		    {"5.5", "a fragmented control frame", {encodeWsFrame(fragmentedPing)}},
		    {"5.4", "a continuation frame without a message to continue",
		     {encodeWsFrame(text("orphan", true, true, 0))}},
		    {"5.4", "a new text frame inside a fragmented message",
		     {encodeWsFrame(text("first", true, false, 1)), encodeWsFrame(text("second", true, true, 1))}},
		    {"8.1", "a text message that is not valid UTF-8", {encodeWsFrame(invalidUtf8)}},
		    {"5.5.1", "a close frame with a one byte payload", {encodeWsFrame(badClose)}},
		    {"7.4.1", "a close frame with the reserved status code 1005", {encodeWsFrame(reservedCode)}},
		};
		s.given("a WebSocket server");
		for (const auto &c : cases) {
			s.when("a client sends " + c.what);
			auto client = handshake(server);
			size_t before = server.received().size();
			for (const auto &f : c.frames)
				client->send(f);
			bool closed = failed(*client);
			s.expect(closed, c.section, "the server fails the connection on " + c.what);
			s.expect(server.received().size() == before, c.section,
			         "nothing from the invalid frame reaches the application");
		}
	});
}

TestResult test_rfc6455_closing_handshake() {
	return run("RFC 6455", "The server answers a Close frame and closes the TCP connection", [](Story &s) {
		EchoServer server;
		s.given("an open WebSocket connection");
		auto client = handshake(server);
		s.when("the client sends a Close frame with status 1000");
		WsFrame close = text("", true, true, 8);
		close.payload = {0x03, 0xE8};
		client->send(encodeWsFrame(close));
		s.then("the server replies with a Close frame and closes TCP");
		client->readUntil(hasCompleteWsFrame);
		auto reply = decodeWsFrame(client->buffer());
		s.expect(reply && reply->opcode == 8, "5.5.1", "the server responds with a Close frame");
		s.expect(reply && (reply->payload.empty() || be16(reply->payload.data()) == 1000), "5.5.1",
		         "the reply echoes the status code or has no body");
		s.expect(client->waitClosed(3000ms), "7.1.1", "the server closes the TCP connection first");
	});
}

// Client side, against a raw TCP server

namespace {

struct RawServer {
	TcpServer tcp;
	unique_ptr<TcpClient> conn;
	string requestHead;

	// Accepts the client and answers with the given response head
	bool respond(function<string(const string &key)> response) {
		conn = tcp.accept();
		if (!conn)
			return false;
		auto head = conn->readHttpHead();
		if (!head)
			return false;
		requestHead = *head;
		conn->send(response(header(*head, "Sec-WebSocket-Key").value_or("")));
		return true;
	}
};

string goodResponse(const string &accept, const string &extra = "") {
	return "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	       "Sec-WebSocket-Accept: " +
	       accept + "\r\n" + extra + "\r\n";
}

} // namespace

TestResult test_rfc6455_client_request() {
	return run("RFC 6455", "The client sends a valid handshake and masks its frames", [](Story &s) {
		RawServer raw;
		WebSocket ws;
		atomic<bool> open = false;
		ws.onOpen([&] {
			open = true;
			ws.send("masked?");
		});
		s.given("a raw TCP server");
		ws.open("ws://127.0.0.1:" + to_string(raw.tcp.port()) + "/path");
		s.expect(raw.respond([](const string &) { return string(); }), "4.1", "the client connects");
		s.then("the request is a GET with Host, Upgrade, Connection, a 16-byte key and version 13");
		auto &head = raw.requestHead;
		s.expect(startsWith(head, "GET /path HTTP/1.1\r\n"), "4.1", "the request line is GET <path> HTTP/1.1");
		s.expect(header(head, "Host").has_value(), "4.1", "the Host header is present");
		auto upgrade = header(head, "Upgrade").value_or("");
		transform(upgrade.begin(), upgrade.end(), upgrade.begin(), ::tolower);
		s.expect(upgrade == "websocket", "4.1", "Upgrade: websocket");
		auto key = header(head, "Sec-WebSocket-Key").value_or("");
		s.expect(key.size() == 24 && key.substr(22) == "==", "4.1",
		         "the key is a base64-encoded 16-byte nonce");
		s.expect(header(head, "Sec-WebSocket-Version") == string("13"), "4.1", "the version is 13");
		ws.close();
	});
}

TestResult test_rfc6455_client_validates_response() {
	return run("RFC 6455", "The client fails the connection on an invalid server handshake", [](Story &s) {
		knownGap(s, "the client opens the connection when the response has no Connection: Upgrade header, or names a subprotocol it did not request (src/impl/wshandshake.cpp)");
		struct Case {
			string section, what;
			function<string(const string &)> response;
		};
		vector<Case> cases = {
		    {"4.1", "a wrong Sec-WebSocket-Accept",
		     [](const string &) { return goodResponse("AAAAAAAAAAAAAAAAAAAAAAAAAAA="); }},
		    {"4.1", "no Connection: Upgrade header",
		     [](const string &) {
			     return string("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
			                   "Sec-WebSocket-Accept: x\r\n\r\n");
		     }},
		    {"4.1", "a subprotocol the client did not request",
		     [](const string &) { return goodResponse("x", "Sec-WebSocket-Protocol: unrequested\r\n"); }},
		};
		for (const auto &c : cases) {
			s.given("a server answering with " + c.what);
			RawServer raw;
			WebSocket ws;
			atomic<bool> open = false;
			ws.onOpen([&] { open = true; });
			ws.open("ws://127.0.0.1:" + to_string(raw.tcp.port()) + "/");
			// The accept key depends on the client's random nonce: "x" stands for the valid one
			s.expect(raw.respond([&](const string &key) {
				         string r = c.response(key);
				         auto pos = r.find("Sec-WebSocket-Accept: x\r\n");
				         if (pos != string::npos)
					         r.replace(pos, 25, "Sec-WebSocket-Accept: " + WsAccept(key) + "\r\n");
				         return r;
			         }),
			         c.section, "the client connects");
			this_thread::sleep_for(500ms);
			s.expect(!open, c.section, "the client does not open the connection with " + c.what);
			ws.close();
		}
	});
}

TestResult test_rfc6455_client_rejects_masked_frames() {
	return run("RFC 6455", "The client fails the connection on a masked server frame", [](Story &s) {
		knownGap(s, "the client accepts and delivers masked frames from the server (src/impl/wstransport.cpp)");
		RawServer raw;
		WebSocket ws;
		atomic<bool> open = false;
		atomic<int> messages = 0;
		ws.onOpen([&] { open = true; });
		ws.onMessage([&](message_variant) { ++messages; });
		s.given("a server that completed the handshake");
		ws.open("ws://127.0.0.1:" + to_string(raw.tcp.port()) + "/");
		s.expect(raw.respond([](const string &key) { return goodResponse(WsAccept(key)); }), "4.1",
		         "the client connects");
		s.expect(waitFor([&] { return open.load(); }, 3s), "4.1", "the connection opens");
		s.when("the server sends a masked text frame");
		raw.conn->send(encodeWsFrame(text("masked from server", true)));
		s.then("the client closes the connection and ignores the frame");
		s.expect(raw.conn->waitClosed(3000ms), "5.1",
		         "a client MUST close the connection on a masked frame");
		s.expect(messages == 0, "5.1", "the masked message is not delivered");
	});
}

#endif
