#!/usr/bin/env python3
"""RTSP 慢客户端背压端到端测试。

通常由 scripts/run_tc_backpressure.sh 在用户+网络命名空间
（`unshare -rn`）中启动，以便使用 tc。测试用 tc netem 只对慢客户端的
目标端口限速：

- 慢客户端：SO_RCVBUF 很小，完成握手后不再读取；
- 快客户端：正常握手并持续读取 RTP。

断言：
1. 慢客户端写队列水位持续 >=90% 后被踢出（从
   /api/v1/rtsp/sessions 消失；零窗口下 FIN 无法送达，因此以指标消失
   作为踢出判据）；
2. 慢客户端被踢后，快客户端仍在继续收流。
"""

import argparse
import json
import select
import socket
import subprocess
import sys
import threading
import time
import urllib.request

HOST = "127.0.0.1"


def recv_headers(sock):
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            raise RuntimeError("connection closed while reading response")
        data += chunk
    head, _, rest = data.partition(b"\r\n\r\n")
    return head.decode(errors="replace"), rest


def request(sock, method, url, cseq, extra="", session=None):
    req = f"{method} {url} RTSP/1.0\r\nCSeq: {cseq}\r\n"
    if session:
        req += f"Session: {session}\r\n"
    req += extra
    req += "\r\n"
    sock.sendall(req.encode())
    head, _ = recv_headers(sock)
    return head


def header_value(head, name):
    for line in head.split("\r\n")[1:]:
        if line.lower().startswith(name.lower() + ":"):
            return line.split(":", 1)[1].strip()
    return ""


def handshake(port, url, rcvbuf=None):
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    if rcvbuf is not None:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    sock.connect((HOST, port))
    sock.settimeout(10)

    head = request(sock, "OPTIONS", url, 1)
    if "200" not in head.split("\r\n")[0]:
        raise RuntimeError(f"OPTIONS failed: {head}")
    head = request(sock, "DESCRIBE", url, 2, "Accept: application/sdp\r\n")
    if "200" not in head.split("\r\n")[0]:
        raise RuntimeError(f"DESCRIBE failed: {head}")
    head = request(
        sock,
        "SETUP",
        url + "/track0",
        3,
        "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n",
    )
    if "200" not in head.split("\r\n")[0]:
        raise RuntimeError(f"SETUP failed: {head}")
    session = header_value(head, "Session").split(";")[0]
    head = request(sock, "PLAY", url, 4, session=session)
    if "200" not in head.split("\r\n")[0]:
        raise RuntimeError(f"PLAY failed: {head}")
    return sock


def shape_slow_port(port, rate):
    cmds = [
        ["tc", "qdisc", "add", "dev", "lo", "root", "handle", "1:", "prio",
         "bands", "3"],
        ["tc", "qdisc", "add", "dev", "lo", "parent", "1:3", "handle", "30:",
         "netem", "rate", rate],
        ["tc", "filter", "add", "dev", "lo", "parent", "1:", "protocol", "ip",
         "prio", "1", "u32", "match", "ip", "dport", str(port), "0xffff",
         "flowid", "1:3"],
    ]
    for cmd in cmds:
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.PIPE)


def query_slow_metrics(api_url, port):
    try:
        with urllib.request.urlopen(api_url, timeout=0.5) as resp:
            data = json.load(resp)
    except Exception:
        return None
    suffix = f"_{port}"
    for sess in data.get("sessions", []):
        for client in sess.get("client_details", []):
            if client.get("client", "").endswith(suffix):
                return {
                    "watermark": client.get("watermark"),
                    "drops": client.get("backpressure_drops"),
                    "kbps": client.get("output_kbps"),
                }
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8554,
                        help="RTSP 端口（默认 8554）")
    parser.add_argument("--http-port", type=int, default=8080,
                        help="HTTP API 端口（默认 8080）")
    parser.add_argument("--max-wait", type=float, default=15.0,
                        help="等待慢客户端被踢的最长秒数（默认 15）")
    parser.add_argument("--rate", default="128kbit",
                        help="慢客户端限速（tc netem rate，默认 128kbit）")
    parser.add_argument("--rcvbuf", type=int, default=4096,
                        help="慢客户端 SO_RCVBUF（默认 4096）")
    args = parser.parse_args()

    url = f"rtsp://{HOST}:{args.port}/live"
    api_url = f"http://{HOST}:{args.http_port}/api/v1/rtsp/sessions"

    slow = handshake(args.port, url, rcvbuf=args.rcvbuf)
    slow_port = slow.getsockname()[1]
    print(f"[tc-test] slow client port={slow_port}", flush=True)
    shape_slow_port(slow_port, args.rate)

    fast = handshake(args.port, url)
    fast_bytes = [0]
    fast_stop = threading.Event()

    def drain():
        fast.settimeout(0.2)
        while not fast_stop.is_set():
            try:
                chunk = fast.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                return
            if not chunk:
                return
            fast_bytes[0] += len(chunk)

    reader = threading.Thread(target=drain, daemon=True)
    reader.start()

    # 慢客户端不读数据。MSG_PEEK 在仍有积压数据时看不到 EOF，零窗口下
    # FIN 也无法送达，因此主判据是它从指标接口消失；POLLRDHUP 作为
    # 次要判据（某些内核/时序下 FIN 能先到）。
    rdhup = getattr(select, "POLLRDHUP", 0x2000)
    poller = select.poll()
    poller.register(slow, select.POLLIN | rdhup)
    start = time.time()
    deadline = start + args.max_wait
    kicked_at = None
    last_metrics = None
    seen = False
    last_query = 0.0
    while time.time() < deadline:
        for _, revents in poller.poll(200):
            if revents & (rdhup | select.POLLHUP | select.POLLERR):
                kicked_at = time.time() - start
                break
        if kicked_at is not None:
            break
        now = time.time()
        if now - last_query >= 1.0:
            last_query = now
            metrics = query_slow_metrics(api_url, slow_port)
            if metrics:
                seen = True
                last_metrics = metrics
                print(f"[tc-test] t={now - start:.1f}s slow {metrics}",
                      flush=True)
            elif seen:
                kicked_at = now - start
                break

    fast_before = fast_bytes[0]
    time.sleep(2.0)
    fast_after = fast_bytes[0]

    state = f"{kicked_at:.1f}s" if kicked_at is not None else "NO"
    print(f"[tc-test] slow kicked={state}", flush=True)
    print(f"[tc-test] last slow metrics={last_metrics}", flush=True)
    print(f"[tc-test] fast bytes before={fast_before} after={fast_after} "
          f"delta={fast_after - fast_before}", flush=True)

    fast_stop.set()
    reader.join(timeout=2)
    slow.close()
    fast.close()

    ok = kicked_at is not None and fast_after > fast_before
    print("[tc-test] RESULT:", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
