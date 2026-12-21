import sys

# instrument.py dtlstransport.cpp
# Adds counters to the OpenSSL backend of src/impl/dtlstransport.cpp, in place, for measuring only:
# receive tasks queued and run, the lowest value of the receive counter, retransmission timers armed
# and the ones that ran a receive. They are printed as one JSON line prefixed with "DEBUG " to stderr
# when the process exits. With DEBUG_DROP=<percent> in the environment, that share of incoming DTLS
# records is dropped while the handshake is running. Works on master and on this PR.

HEADER = '''std::atomic<long> DebugDoRecv{0}, DebugEnqueued{0}, DebugTimers{0}, DebugTimerRuns{0}, DebugWaiting{0}, DebugMaxWaiting{0}, DebugMinCount{0}, DebugConnectedMinCount{0};
static void debugMin(std::atomic<long> &target, long value) { long m = target.load(); while (value < m && !target.compare_exchange_weak(m, value)) {} }
static void debugWaiting(long delta) { long w = (DebugWaiting += delta); long m = DebugMaxWaiting.load(); while (w > m && !DebugMaxWaiting.compare_exchange_weak(m, w)) {} }
struct DebugReport { ~DebugReport() { fprintf(stderr, "DEBUG {\\"do_recv\\": %ld, \\"enqueued\\": %ld, \\"timers_armed\\": %ld, \\"timers_acted\\": %ld, \\"max_waiting\\": %ld, \\"min_count\\": %ld, \\"min_count_connected\\": %ld}\\n", DebugDoRecv.load(), DebugEnqueued.load(), DebugTimers.load(), DebugTimerRuns.load(), DebugMaxWaiting.load(), DebugMinCount.load(), DebugConnectedMinCount.load()); } } debugReport;
'''


def replace(text : str, old : str, new : str) -> str:
	assert text.count(old) == 1, old[:60]
	return text.replace(old, new)


def instrument(text : str) -> str:
	text = replace(text, 'namespace rtc::impl {\n\nvoid DtlsTransport::enqueueRecv() {', 'namespace rtc::impl {\n\n' + HEADER + '\nvoid DtlsTransport::enqueueRecv() {')
	text = replace(text, '''	++mPendingRecvCount;

	ThreadPool::Instance().enqueue([weak_this = weak_from_this()]() {
		if (auto locked = weak_this.lock())''', '''	++mPendingRecvCount;
	++DebugEnqueued;
	debugWaiting(1);

	ThreadPool::Instance().enqueue([weak_this = weak_from_this()]() {
		debugWaiting(-1);
		if (auto locked = weak_this.lock())''')
	index = text.index('#else // OPENSSL')
	head, openssl = text[:index], text[index:]
	openssl = replace(openssl, '''	std::lock_guard lock(mRecvMutex);
	--mPendingRecvCount;
''', '''	std::lock_guard lock(mRecvMutex);
	--mPendingRecvCount;
	++DebugDoRecv;
	debugMin(DebugMinCount, mPendingRecvCount.load());
	if (state() == State::Connected)
		debugMin(DebugConnectedMinCount, mPendingRecvCount.load());
''')
	openssl = replace(openssl, '''	PLOG_VERBOSE << "Incoming size=" << message->size();
	if (mIncomingQueue.tryPush''', '''	PLOG_VERBOSE << "Incoming size=" << message->size();
	if (state() == State::Connecting && getenv("DEBUG_DROP") && (rand() % 100) < atoi(getenv("DEBUG_DROP"))) return;
	if (mIncomingQueue.tryPush''')
	openssl = replace(openssl, '		LOG_VERBOSE << "DTLS retransmit timeout is " << timeout.count() << "ms";\n',
		'		LOG_VERBOSE << "DTLS retransmit timeout is " << timeout.count() << "ms";\n		++DebugTimers;\n')
	text = head + openssl
	if 'void DtlsTransport::scheduleRecv' in text: # this PR: the timer callback is in scheduleRecv()
		start = text.index('void DtlsTransport::scheduleRecv')
		end = text.index('\n}\n', start)
		body = text[start:end]
		for call in ('locked->enqueueRecv();', 'locked->doRecv();'):
			body = body.replace(call, '{ ++DebugTimerRuns; ' + call + ' }')
		text = text[:start] + body + text[end:]
	else: # master: the timer callback is in handleTimeout()
		text = replace(text, '''		ThreadPool::Instance().schedule(timeout, [weak_this = weak_from_this()]() {
			if (auto locked = weak_this.lock())
				locked->doRecv();
		});''', '''		ThreadPool::Instance().schedule(timeout, [weak_this = weak_from_this()]() {
			if (auto locked = weak_this.lock()) {
				++DebugTimerRuns;
				locked->doRecv();
			}
		});''')
	return text


if __name__ == '__main__':
	path = sys.argv[1]
	with open(path) as file:
		text = file.read()
	with open(path, 'w') as file:
		file.write(instrument(text))
