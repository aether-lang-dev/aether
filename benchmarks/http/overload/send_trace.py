"""Trace the existing HTTPConnection.send calls without changing request bytes."""
import http.client
import sys
import time
from unittest.mock import patch

import run


def capture(*args):
    streams = []
    if sys.platform == 'linux':
        assert time.get_clock_info('perf_counter').implementation == 'clock_gettime(CLOCK_MONOTONIC)'

    class TraceConnection(http.client.HTTPConnection):
        def __init__(self, *a, **kw):
            super().__init__(*a, **kw)
            # The driver constructs connections in client index order.
            self.calls = []
            streams.append(self.calls)

        def send(self, data):
            start = run.CLOCK()
            super().send(data)
            end = run.CLOCK()
            self.calls.append((start, end, data))

    with patch.object(http.client, 'HTTPConnection', TraceConnection):
        result = run.run(*args)

    # Decode only after timing. Keep no header bytes in the trace.
    sends = []
    for stream in streams:
        assert len(stream) % 2 == 0
        rows = []
        for (h0, h1, header), (b0, b1, body) in zip(stream[::2], stream[1::2]):
            verb, path, version = header.split(b'\r\n', 1)[0].split()
            assert verb == b'POST' and version == b'HTTP/1.1'
            assert header.endswith(b'\r\n\r\n') and b'\r\nContent-Length: 1\r\n' in header
            assert len(body) == 1 and body.isdigit()
            rows.append([path.decode('ascii'), int(body), h0, h1, b0, b1])
        sends.append(rows)
    return result, sends


def pair(record, events, routes, reads, sends, steps, linux):
    """Reconcile accepted replies by actor order, never by handler arrival order."""
    assert len(sends) == 16
    n = len(record['rows'])
    assert len(events) == len(routes) == len(reads) == 24 + n*17
    for j, stream in enumerate(sends):
        assert len(stream) == 1 + n + (n + 8 if j == 0 else 0)
        prior = 0
        for path, key, h0, h1, b0, b1 in stream:
            assert 0 <= key < 8 and h0 > 0 and prior <= h0 <= h1 <= b0 <= b1
            prior = b1
    matched = {}
    offset_low, offset_high = -float('inf'), float('inf')

    def link(index, call):
        path, key, h0, h1, b0, b1 = call
        assert index not in matched and events[index][:3] == [key, ['/read', '/add', '/increment'].index(path), 200]
        row = reads[index]
        if linux:
            assert h0 <= row[2] and b0 <= (row[4] or row[2])
        matched[index] = call

    for j, stream in enumerate(sends):
        assert stream[0][:2] == ['/read', j % 8]
        link(j, stream[0])
    for j, call in enumerate(sends[0][-8:]):
        assert call[:2] == ['/read', j]
        link(len(events)-8+j, call)

    counts = [0]*8
    for wave, (batch, probe) in enumerate(record['rows']):
        lo = 16 + wave*17
        accepted = {}
        for i in sorted(range(lo, lo+17), key=lambda i: routes[i][5]):
            key, _, status = events[i][:3]
            if status == 200:
                counts[key] += 1
                accepted[key, counts[key]] = i
        for j, (key, status, response, start, end) in enumerate(batch + [probe]):
            call = sends[j][1+wave] if 0 < j < 16 else sends[0][1+2*wave+(j==16)]
            assert call[:2] == ['/add' if steps else '/increment', key]
            # Client row times share one offset, including untimed warmups.
            offset_low = max(offset_low, call[5]-end)
            offset_high = min(offset_high, call[2]-start)
            if status == 429:
                # No unique sequence in a refusal. Keep grouped status checks.
                assert response == 'full' and j != 16
                continue
            seq = int(response.split(':')[0])
            assert status == 200 and (key, seq) in accepted
            i = accepted.pop((key, seq))
            assert (i == lo+16) == (j == 16)
            link(i, call)
            if linux:
                offset_low = max(offset_low, events[i][6]-end)
        assert not accepted
    assert offset_low <= offset_high
    assert len(matched) == sum(e[2] == 200 for e in events)
    return matched


def faults(record, events, routes, reads, sends, steps):
    def reject(bad, samples=reads, linux=False):
        try:
            pair(record, events, routes, samples, bad, steps, linux)
        except AssertionError:
            return
        raise AssertionError('undetected send trace fault')

    reject(sends[:-1])
    reject([sends[0][:-1]] + sends[1:])
    for field, value in enumerate(('/read', 8, 0, 0, 0, 0)):
        bad = [[row[:] for row in stream] for stream in sends]
        bad[0][1][field] = value
        reject(bad)
    if sys.platform != 'linux':
        return  # Windows smoke has no shared epoch with the C timestamps.
    for field in (2, 4):
        samples = [s[:] for s in reads]
        samples[0][field] = 1
        reject(sends, samples, True)
