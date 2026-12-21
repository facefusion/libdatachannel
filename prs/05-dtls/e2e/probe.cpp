// probe.cpp: two peer connections with a DataChannel, then N messages of 1 KiB (default 20000).
// Build against an instrumented library (instrument.py); WAIT=<ms> waits after the channel opens,
// so the handshake timers fire on the connected transport before the messages are sent.
#include <rtc/rtc.hpp>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
using namespace rtc; using namespace std; using namespace chrono_literals;
int main(int argc, char **argv) {
	int count = argc > 1 ? atoi(argv[1]) : 20000;
	InitLogger(LogLevel::Warning);
	Configuration c; c.disableAutoNegotiation = false;
	PeerConnection a(c), b(c);
	a.onLocalDescription([&](Description d) { b.setRemoteDescription(d); });
	a.onLocalCandidate([&](Candidate x) { b.addRemoteCandidate(x); });
	b.onLocalDescription([&](Description d) { a.setRemoteDescription(d); });
	b.onLocalCandidate([&](Candidate x) { a.addRemoteCandidate(x); });
	atomic<int> got = 0; shared_ptr<DataChannel> bdc;
	b.onDataChannel([&](shared_ptr<DataChannel> dc) { bdc = dc; dc->onMessage([&](message_variant) { ++got; }); });
	auto dc = a.createDataChannel("x");
	while (!dc->isOpen()) this_thread::sleep_for(10ms);
	if (getenv("WAIT")) this_thread::sleep_for(chrono::milliseconds(atoi(getenv("WAIT"))));
	auto t0 = chrono::steady_clock::now();
	string payload(1024, 'm');
	for (int i = 0; i < count; ++i) { while (dc->bufferedAmount() > (1 << 20)) this_thread::sleep_for(1ms); dc->send(payload); }
	while (got < count) this_thread::sleep_for(1ms);
	double s = chrono::duration<double>(chrono::steady_clock::now() - t0).count();
	cerr << "messages=" << got << " seconds=" << s << endl;
	a.close(); b.close(); this_thread::sleep_for(500ms);
	return 0;
}
