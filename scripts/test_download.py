#!/usr/bin/env python3
import hashlib
from pathlib import Path
import re
import socket
import socketserver
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
DATA = bytes(range(256)) * 4096


def wait_for(check, timeout=20):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            if check():
                return
        except (OSError, ValueError):
            pass
        time.sleep(.02)
    raise AssertionError('Timed out waiting for download')


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def request(number, line):
    with socket.create_connection(('127.0.0.1', number), timeout=3) as sock:
        sock.sendall((line + '\n').encode())
        sock.shutdown(socket.SHUT_WR)
        result = b''
        while True:
            chunk = sock.recv(8192)
            if not chunk:
                return result
            result += chunk


class Source(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, data, delay=0, corrupt=False, truncate=False, single=False):
        self.data, self.delay, self.corrupt = data, delay, corrupt
        self.truncate, self.single = truncate, single
        self.requests = []
        super().__init__(('127.0.0.1', 0), SourceHandler)
        threading.Thread(target=self.serve_forever, daemon=True).start()


class SourceHandler(socketserver.StreamRequestHandler):
    def handle(self):
        try:
            for line in self.rfile:
                command, name, begin, end = line.decode().strip().strip('<>').split()
                begin, end = int(begin), int(end)
                assert command == 'GET' and 0 < end - begin <= 1024
                self.server.requests.append(begin)
                time.sleep(self.server.delay)
                data = self.server.data[begin:end]
                if self.server.corrupt:
                    data = bytes(value ^ 255 for value in data)
                if self.server.truncate:
                    self.server.truncate = False
                    self.wfile.write(f'<GET ok {len(data)}>\n'.encode() + data[:3])
                    return
                self.wfile.write(f'<GET ok {len(data)}>\n'.encode() + data)
                self.wfile.flush()
                if self.server.single:
                    return
        except (BrokenPipeError, ConnectionResetError):
            pass


def main():
    subprocess.run(['make', '-C', str(ROOT)], check=True)
    processes, logs, sources = [], [], []
    with tempfile.TemporaryDirectory(prefix='cs4390-download-test-') as temp:
        work = Path(temp)
        tracker_port = port()

        def start(program, directory):
            log = open(directory / f'{program}.log', 'ab')
            logs.append(log)
            process = subprocess.Popen([str(ROOT / 'build' / program / program)], cwd=directory,
                                       stdin=subprocess.PIPE, stdout=log, stderr=log)
            processes.append(process)
            return process

        def peer(name, data=None):
            directory = work / name
            directory.mkdir(exist_ok=True)
            (directory / 'shared').mkdir(exist_ok=True)
            if data is not None:
                (directory / 'shared/file.bin').write_bytes(data)
            number = port()
            (directory / 'clientThreadConfig.cfg').write_text(f'{tracker_port}\n127.0.0.1\n60\n')
            (directory / 'downloadConfig.cfg').write_text('threads = 4\nsegment_size = 4096\nchunk_delay_ms = 0\n')
            (directory / 'serverThreadConfig.cfg').write_text(f'{number}\nshared\n')
            process = start('peer', directory)
            wait_for(lambda: request(number, '<GET missing 0 1>') == b'<GET ferr>\n')
            return process, directory, number

        def command(process, line):
            process.stdin.write((line + '\n').encode())
            process.stdin.flush()

        def register(name, data, number):
            digest = hashlib.md5(data).hexdigest()
            reply = request(tracker_port, f'<createtracker {name} {len(data)} demo {digest} 127.0.0.1 {number}>')
            assert reply == b'<createtracker succ>\n', reply

        def completed(directory, name, data):
            path = directory / 'shared' / name
            return path.exists() and hashlib.md5(path.read_bytes()).digest() == hashlib.md5(data).digest() and not (directory / 'cache' / (name + '.track')).exists()

        def source(data, **options):
            server = Source(data, **options)
            sources.append(server)
            return server, server.server_address[1]

        try:
            (work / 'sconfig').write_text(f'{tracker_port}\ntorrents\n120\n')
            start('tracker', work)
            wait_for(lambda: request(tracker_port, '<REQ LIST>') == b'<REP LIST 0>\n<REP LIST END>\n')
            seed1, _, seed_port1 = peer('seed1', DATA)
            seed2, _, seed_port2 = peer('seed2', DATA)
            tracker = work / 'torrents/file.bin.track'
            wait_for(lambda: tracker.exists() and tracker.read_text().count('127.0.0.1:') == 2)
            lines = tracker.read_text().splitlines()
            now = int(time.time())
            tracker.write_text('\n'.join(line.rsplit(':', 1)[0] + f':{now}' if line.startswith('127.') else line for line in lines) + '\n')
            dead_port = port()
            assert request(tracker_port, f'<updatetracker file.bin 0 {len(DATA)} 127.0.0.1 {dead_port}>').endswith(b'succ>\n')
            register('empty.bin', b'', seed_port1)
            reader, directory, reader_port = peer('reader')
            command(reader, 'GET file.bin.track')
            command(reader, 'GET empty.bin.track')
            wait_for(lambda: completed(directory, 'file.bin', DATA) and completed(directory, 'empty.bin', b''))
            wait_for(lambda: (directory / 'peer.log').read_text().count('download complete, MD5 OK in ') == 2)
            text = (directory / 'peer.log').read_text()
            timings = re.findall(r'File (?:file.bin|empty.bin) download complete, MD5 OK in ([0-9]+\.[0-9]{3}) seconds', text)
            assert len(timings) == 2 and all(float(seconds) >= 0 for seconds in timings)
            assert f'127.0.0.1 {seed_port1}' in text and f'127.0.0.1 {seed_port2}' in text
            assert request(reader_port, '<GET file.bin 0 1024>') == b'<GET ok 1024>\n' + DATA[:1024]
            assert request(reader_port, '<GET file.bin 0 1025>') == b'<GET invalid>\n'
            assert not (directory / 'cache/file.bin.progress').exists()
            print('PASS concurrent files, multiple seeds, dead-peer fallback, binary data, empty files, and cache cleanup', flush=True)

            command(reader, 'GET file.bin.track')
            wait_for(lambda: (directory / 'peer.log').read_text().count('Tracker file file.bin.track received') == 2)
            wait_for(lambda: not (directory / 'cache/file.bin.track').exists())
            seed1.terminate()
            seed2.terminate()
            seed1.wait(timeout=5)
            seed2.wait(timeout=5)
            relay, relay_dir, _ = peer('relay')
            command(relay, 'GET file.bin.track')
            wait_for(lambda: completed(relay_dir, 'file.bin', DATA))
            print('PASS downloaded files remain shareable after original seeds stop', flush=True)

            slow, slow_port = source(DATA, delay=.001, truncate=True)
            register('resume.bin', DATA, slow_port)
            resumable, resume_dir, resume_port = peer('resumable')
            command(resumable, 'GET resume.bin.track')
            record = resume_dir / 'cache/resume.bin.progress'
            wait_for(lambda: record.exists() and b'1' in record.read_bytes().split(b'\n', 1)[1])
            bitmap = record.read_bytes().split(b'\n', 1)[1]
            saved = bitmap.index(b'1')
            pending = bitmap.rindex(b'0')
            assert request(resume_port, f'<GET resume.bin {saved * 4096} {saved * 4096 + 1024}>') == b'<GET ok 1024>\n' + DATA[saved * 4096:saved * 4096 + 1024]
            assert request(resume_port, f'<GET resume.bin {pending * 4096} {pending * 4096 + 1024}>') == b'<GET ferr>\n'
            resumable.kill()
            resumable.wait(timeout=5)
            checkpoint = len(slow.requests)
            restart = start('peer', resume_dir)
            wait_for(lambda: completed(resume_dir, 'resume.bin', DATA))
            assert saved * 4096 not in slow.requests[checkpoint:]
            print('PASS truncated transfers, partial sharing, process interruption, and resume without redownloading saved segments', flush=True)

            good, good_port = source(DATA[:65536])
            bad, bad_port = source(DATA[:65536], corrupt=True)
            register('checksum.bin', DATA[:65536], good_port)
            request(tracker_port, f'<updatetracker checksum.bin 0 65536 127.0.0.1 {bad_port}>')
            path = work / 'torrents/checksum.bin.track'
            lines = path.read_text().splitlines()
            path.write_text('\n'.join(line.rsplit(':', 1)[0] + f':{now + 100}' if line.startswith(f'127.0.0.1:{bad_port}:') else line for line in lines) + '\n')
            command(reader, 'GET checksum.bin.track')
            wait_for(lambda: completed(directory, 'checksum.bin', DATA[:65536]))
            assert bad.requests and good.requests
            assert 'File MD5 mismatch for checksum.bin' in (directory / 'peer.log').read_text()
            print('PASS checksum rejection and recovery using another seed', flush=True)

            newcomer, newcomer_port = source(DATA[:32768])
            register('refresh.bin', DATA[:32768], port())
            command(reader, 'GET refresh.bin.track')
            wait_for(lambda: (directory / 'cache/refresh.bin.progress').exists())
            request(tracker_port, f'<updatetracker refresh.bin 0 32768 127.0.0.1 {newcomer_port}>')
            wait_for(lambda: completed(directory, 'refresh.bin', DATA[:32768]))
            print('PASS tracker refresh discovers a newly available peer', flush=True)

            left, left_port = source(DATA[:10003])
            right, right_port = source(DATA[:10003])
            register('split.bin', DATA[:10003], left_port)
            request(tracker_port, f'<updatetracker split.bin 0 0 127.0.0.1 {left_port}>')
            request(tracker_port, f'<updatetracker split.bin 0 1500 127.0.0.1 {left_port}>')
            request(tracker_port, f'<updatetracker split.bin 1500 10003 127.0.0.1 {right_port}>')
            command(reader, 'GET split.bin.track')
            wait_for(lambda: completed(directory, 'split.bin', DATA[:10003]))
            assert left.requests and right.requests
            print('PASS unaligned peer ranges and final short chunks', flush=True)

            single, single_port = source(DATA[:8205], single=True)
            register('single.bin', DATA[:8205], single_port)
            command(reader, 'GET single.bin.track')
            wait_for(lambda: completed(directory, 'single.bin', DATA[:8205]))
            print('PASS peers that close their connection after each request', flush=True)

            (directory / 'shared/conflict.bin').write_bytes(b'keep this file')
            register('conflict.bin', DATA[:1024], seed_port1)
            command(reader, 'GET conflict.bin.track')
            wait_for(lambda: 'Existing shared file has no matching progress record' in (directory / 'peer.log').read_text())
            assert (directory / 'shared/conflict.bin').read_bytes() == b'keep this file'
            print('PASS existing unrelated shared files are preserved', flush=True)
            for process in processes:
                if process.poll() is None and process.args[0].endswith('/peer'):
                    command(process, 'quit')
                    assert process.wait(timeout=10) == 0
            print('PASS clean shutdown', flush=True)
        except BaseException:
            for path in work.rglob('*.log'):
                print(str(path.relative_to(work)) + ':\n' + path.read_text(errors='replace')[-4000:])
            raise
        finally:
            for process in processes:
                if process.poll() is None:
                    process.terminate()
            for process in processes:
                process.wait(timeout=10)
                if process.stdin:
                    process.stdin.close()
            for server in sources:
                server.shutdown()
                server.server_close()
            for log in logs:
                log.close()


if __name__ == '__main__':
    main()
