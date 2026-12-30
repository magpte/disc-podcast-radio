#!/usr/bin/env python3
import http.server
import json
import os
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

PAYLOAD = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!@#$%^&*()_+-=[]{}"
BIG_256K = b"A" * (256 * 1024)

def build_mp3_noisy():
    frame = bytearray(417)
    frame[0] = 0xFF
    frame[1] = 0xFB
    frame[2] = 0x90
    frame[3] = 0x00
    return (b"\x12" * 50) + bytes(frame) * 4

def build_ts_aac():
    out = bytearray(b"\xFF" * (3 * 188))
    # PAT
    out[0:17] = bytes([0x47,0x40,0x00,0x10, 0x00, 0x00,0xB0,0x0D, 0x00,0x01,0xC1,0x00,0x00, 0x00,0x01,0xE1,0x00])
    # PMT
    o = 188
    out[o:o+22] = bytes([0x47,0x41,0x00,0x10, 0x00, 0x02,0xB0,0x12, 0x00,0x01,0xC1,0x00,0x00,
                         0xE1,0x01, 0xF0,0x00, 0x0F,0xE1,0x01,0xF0,0x00])
    # Audio PES + 16-byte ADTS frame
    o = 376
    out[o:o+13] = bytes([0x47,0x41,0x01,0x10, 0x00,0x00,0x01,0xC0,0x00,0x00,0x80,0x00,0x00])
    out[o+13:o+29] = bytes([0xFF,0xF1,0x50,0x80,0x02,0x1F,0xFC,1,2,3,4,5,6,7,8,9])
    return bytes(out)

NOISY_MP3 = build_mp3_noisy()
TS_AAC = build_ts_aac()

RSS_XML = (
    b'<?xml version="1.0" encoding="UTF-8"?>'
    b'<rss version="2.0"><channel><title>ServerFeed</title>'
    b'<item><title>Ep1</title><enclosure url="https://cdn.test/1.mp3" type="audio/mpeg"/></item>'
    b'</channel></rss>'
)

class ThreadingHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/range":
            rng = self.headers.get("Range")
            if rng and rng.startswith("bytes="):
                start = int(rng[6:].split("-")[0])
                if start >= len(PAYLOAD):
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{len(PAYLOAD)}")
                    self.end_headers()
                    return
                body = PAYLOAD[start:]
                self.send_response(206)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Range", f"bytes {start}-{len(PAYLOAD)-1}/{len(PAYLOAD)}")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_response(200)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Length", str(len(PAYLOAD)))
                self.end_headers()
                self.wfile.write(PAYLOAD)
        elif path == "/noranges":
            self.send_response(200)
            self.send_header("Accept-Ranges", "none")
            self.send_header("Content-Length", str(len(PAYLOAD)))
            self.end_headers()
            self.wfile.write(PAYLOAD)
        elif path == "/chunked":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for i in range(0, len(PAYLOAD), 13):
                c = PAYLOAD[i:i+13]
                self.wfile.write(f"{len(c):x}\r\n".encode() + c + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        elif path == "/redir":
            self.send_response(302)
            self.send_header("Location", "/range")
            self.end_headers()
        elif path == "/stall":
            time.sleep(2.0)
        elif path == "/midstall":
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.end_headers()
            self.wfile.write(b"HELLO")
            self.wfile.flush()
            time.sleep(2.0)
        elif path == "/noisy.mp3":
            rng = self.headers.get("Range")
            start = int(rng[6:].split("-")[0]) if rng and rng.startswith("bytes=") else 0
            body = NOISY_MP3[start:]
            self.send_response(206 if start > 0 else 200)
            if start > 0:
                self.send_header("Content-Range", f"bytes {start}-{len(NOISY_MP3)-1}/{len(NOISY_MP3)}")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/feed.xml":
            inm = self.headers.get("If-None-Match", "")
            if inm == '"etag-v1"':
                self.send_response(304)
                self.send_header("ETag", '"etag-v1"')
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/rss+xml")
            self.send_header("ETag", '"etag-v1"')
            self.send_header("Content-Length", str(len(RSS_XML)))
            self.end_headers()
            self.wfile.write(RSS_XML)
        elif path == "/radio.m3u8":
            body = (
                b"#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXT-X-MEDIA-SEQUENCE:1\n"
                b"#EXTINF:6.0,\nseg1.ts\n#EXTINF:6.0,\nseg2.ts\n"
            )
            self.send_response(200)
            self.send_header("Content-Type", "application/vnd.apple.mpegurl")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path in ("/seg1.ts", "/seg2.ts"):
            self.send_response(200)
            self.send_header("Content-Type", "video/mp2t")
            self.send_header("Content-Length", str(len(TS_AAC)))
            self.end_headers()
            self.wfile.write(TS_AAC)
        elif path == "/big256k.mp3":
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.send_header("Content-Length", str(len(BIG_256K)))
            self.end_headers()
            self.wfile.write(BIG_256K)
        elif path == "/search":
            port = self.server.server_address[1]
            parsed = urllib.parse.urlparse(self.path)
            qs = urllib.parse.parse_qs(parsed.query)
            term = qs.get("term", [""])[0]
            payload = {
                "resultCount": 2,
                "results": [
                    {
                        "collectionId": 1256399960,
                        "collectionName": f"搜索:{term}",
                        "artistName": "测试主播",
                        "primaryGenreName": "社会与文化",
                        "trackCount": 42,
                        "feedUrl": f"http://127.0.0.1:{port}/feed.xml",
                    },
                    {
                        "collectionId": 1256399961,
                        "collectionName": "重复RSS项",
                        "artistName": "主播2",
                        "primaryGenreName": "科技",
                        "trackCount": 5,
                        "feedUrl": f"http://127.0.0.1:{port}/feed.xml",
                    },
                ],
            }
            body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path in ("/cn/rss/toppodcasts/limit=30/json", "/cn/rss/toppodcasts/limit=30/genre=1318/json"):
            payload = {
                "feed": {
                    "entry": [
                        {
                            "id": {"attributes": {"im:id": "1498541229"}},
                            "im:name": {"label": "硅谷101"},
                            "im:artist": {"label": "泓君"},
                            "category": {"attributes": {"label": "科技"}},
                        },
                        {
                            "id": {"attributes": {"im:id": "999999999"}},
                            "im:name": {"label": "无RSS节目"},
                            "im:artist": {"label": "独占主播"},
                            "category": {"attributes": {"label": "科技"}},
                        },
                    ]
                }
            }
            body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/huge_feed.xml":
            pad = "X" * 40000
            parts = ['<?xml version="1.0" encoding="UTF-8"?><rss version="2.0"><channel><title>HugeFeed</title>']
            for i in range(250):
                parts.append(
                    f'<item><title>HugeEp{i}</title>'
                    f'<description>{pad}</description>'
                    f'<enclosure url="https://cdn.test/h{i}.mp3" type="audio/mpeg"/></item>'
                )
            parts.append('</channel></rss>')
            body = "".join(parts).encode("utf-8")
            assert len(body) > 9 * 1024 * 1024
            self.send_response(200)
            self.send_header("Content-Type", "application/xml; charset=utf-8")
            self.send_header("ETag", '"huge-v1"')
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                mv = memoryview(body)
                for off in range(0, len(body), 65536):
                    self.wfile.write(mv[off:off + 65536])
            except (BrokenPipeError, ConnectionResetError):
                pass
        elif path == "/xyz_403":
            body = b'<!doctype html><html lang="zh-CN"><head><title>403</title></head><body>403 FORBIDDEN</body></html>'
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/lookup":
            port = self.server.server_address[1]
            parsed = urllib.parse.urlparse(self.path)
            qs = urllib.parse.parse_qs(parsed.query)
            pid = qs.get("id", [""])[0]
            want_ep = qs.get("entity", [""])[0] == "podcastEpisode"
            if pid == "1498541229":
                results = [
                    {
                        "wrapperType": "collection",
                        "collectionId": 1498541229,
                        "collectionName": "硅谷101",
                        "artistName": "泓君",
                        "primaryGenreName": "科技",
                        "trackCount": 100,
                        "feedUrl": f"http://127.0.0.1:{port}/feed.xml",
                    }
                ]
                if want_ep:
                    results.append({
                        "wrapperType": "podcastEpisode",
                        "trackName": "硅谷Ep1",
                        "trackTimeMillis": 2400000,
                        "episodeUrl": f"http://127.0.0.1:{port}/range",
                    })
                payload = {"resultCount": len(results), "results": results}
            elif pid == "1668626930":
                results = [
                    {
                        "wrapperType": "collection",
                        "collectionId": 1668626930,
                        "collectionName": "霓达播客",
                        "artistName": "Nida",
                        "primaryGenreName": "犯罪纪实",
                        "trackCount": 166,
                        "feedUrl": "https://feed.xyzfm.space/xlgejk3wbj8q",
                    }
                ]
                if want_ep:
                    results.append({
                        "wrapperType": "podcastEpisode",
                        "trackName": "霓达测试单集",
                        "trackTimeMillis": 3360000,
                        "episodeUrl": "https://media.xyzcdn.net/test.m4a",
                    })
                payload = {"resultCount": len(results), "results": results}
            elif pid == "420929545":
                results = [
                    {
                        "wrapperType": "collection",
                        "collectionId": 420929545,
                        "collectionName": "Money Talks",
                        "artistName": "Economist",
                        "primaryGenreName": "商业",
                        "trackCount": 50,
                        "feedUrl": f"http://127.0.0.1:{port}/xyz_403",
                    }
                ]
                if want_ep:
                    results.append({
                        "wrapperType": "podcastEpisode",
                        "trackName": "Fallback Ep",
                        "trackTimeMillis": 1800000,
                        "episodeUrl": "https://sphinx.acast.com/test.mp3",
                    })
                payload = {"resultCount": len(results), "results": results}
            else:
                payload = {"resultCount": 0, "results": []}
            body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.end_headers()

def main():
    build_dir = sys.argv[1]
    with tempfile.TemporaryDirectory() as tmp:
        local_file = os.path.join(tmp, "payload.bin")
        with open(local_file, "wb") as f:
            f.write(PAYLOAD)

        cert = os.path.join(tmp, "cert.pem")
        key = os.path.join(tmp, "key.pem")
        subprocess.check_call([
            "openssl", "req", "-x509", "-newkey", "rsa:2048",
            "-keyout", key, "-out", cert, "-days", "1", "-nodes",
            "-subj", "/CN=127.0.0.1"
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        http_srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        http_port = http_srv.server_address[1]
        threading.Thread(target=http_srv.serve_forever, daemon=True).start()

        https_srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        sctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        sctx.load_cert_chain(certfile=cert, keyfile=key)
        https_srv.socket = sctx.wrap_socket(https_srv.socket, server_side=True)
        https_port = https_srv.server_address[1]
        threading.Thread(target=https_srv.serve_forever, daemon=True).start()

        base = f"http://127.0.0.1:{http_port}"
        hbase = f"https://127.0.0.1:{https_port}"

        env = os.environ.copy()
        env["ASAN_OPTIONS"] = "detect_leaks=1:abort_on_error=1"

        tests = [
            [os.path.join(build_dir, "test_stream_io"), local_file, base, hbase],
            [os.path.join(build_dir, "test_store_rss"), tmp, base],
            [os.path.join(build_dir, "test_mp3_hls"), base],
            [os.path.join(build_dir, "test_downloader"), tmp, base],
            [os.path.join(build_dir, "test_discover_pinyin"), tmp, base],
            [os.path.join(build_dir, "test_dsee_stage")],
        ]
        for cmd in tests:
            print(f"=== Running {os.path.basename(cmd[0])} ===")
            subprocess.check_call(cmd, env=env)

        http_srv.shutdown()
        https_srv.shutdown()
    print("=== ALL HOST ASAN/UBSAN SUITES PASSED ===")

if __name__ == "__main__":
    main()
