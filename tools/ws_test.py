"""Check the live-audio WebSocket: python3 tools/ws_test.py <ip> <session id> [tls]"""
import array, base64, math, os, socket, ssl, struct, sys, time

ip, sid = sys.argv[1], sys.argv[2]
tls = len(sys.argv) > 3 and sys.argv[3] == "tls"


def connect(cookie):
    s = socket.create_connection((ip, 443 if tls else 80), timeout=5)
    if tls:
        # The recorder's certificate is self-signed; this test only checks that audio flows.
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        s = ctx.wrap_socket(s)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET /live HTTP/1.1\r\nHost: {ip}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
               + (f"Cookie: sid={cookie}\r\n" if cookie else "") + "\r\n").encode())
    return s


def recvn(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise EOFError
        b += c
    return b


s = connect(None)
try:
    first = s.recv(1024)
    print("no cookie:", "refused" if b"101" not in first else "ACCEPTED (wrong)")
except (socket.timeout, ConnectionError, ssl.SSLError) as e:
    print("no cookie:", type(e).__name__)
s.close()

s = connect(sid)
resp = b""
while b"\r\n\r\n" not in resp:
    resp += s.recv(1)
print("handshake:", resp.split(b"\r\n")[0].decode())
t0 = time.time()
frames = 0
samples = array.array("h")
while time.time() - t0 < 5:
    h = recvn(s, 2)
    ln = h[1] & 0x7F
    if ln == 126:
        ln = struct.unpack(">H", recvn(s, 2))[0]
    elif ln == 127:
        ln = struct.unpack(">Q", recvn(s, 8))[0]
    data = recvn(s, ln)
    if h[0] & 0x0F == 2:
        frames += 1
        samples.frombytes(data)
dt = time.time() - t0
rms = math.sqrt(sum(x * x for x in samples) / len(samples))
print(f"{frames} frames in {dt:.1f} s = {len(samples) / dt:.0f} samples/s (expect 48000), RMS {rms:.0f}")
s.close()
