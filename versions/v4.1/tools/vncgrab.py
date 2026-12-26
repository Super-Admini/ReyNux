# -*- coding: utf-8 -*-
"""VNC 抓屏/操作工具：通过 VMware 内置 VNC 读取 framebuffer 存 PNG（RFB 3.8，None 认证）。

用法：
    python tools/vncgrab.py out.png
    python tools/vncgrab.py --click 960,60 out.png          # 先点击再截图
    python tools/vncgrab.py --dblclick 60,60 --wait 3 out.png
    python tools/vncgrab.py --move 300,300 --click 60,60 out.png
    python tools/vncgrab.py --crop 0,0,420,80 --zoom 3 out.png

之所以能操作：VMware 的 VNC 会接受 PointerEvent 并把它投给客户机的指针设备，
所以"点一下再截图"可以在无人值守的情况下走完"打开窗口 → 核对内容"的流程。
"""
import socket, struct, sys, time, zlib

HOST, PORT = "127.0.0.1", 5901


def recv_exact(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise IOError("closed")
        b += c
    return b


def png_write(path, w, h, rgb):
    raw = b"".join(b"\x00" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(typ, data):
        c = typ + data
        return struct.pack(">I", len(data)) + c + struct.pack(">I", zlib.crc32(c))

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    out = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
           + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    open(path, "wb").write(out)


def crop_zoom(w, h, rgb, crop, zoom):
    if not crop and zoom <= 1:
        return w, h, rgb
    if crop:
        cx, cy, cw, ch = crop
        cx = max(0, min(cx, w - 1))
        cy = max(0, min(cy, h - 1))
        cw = max(1, min(cw, w - cx))
        ch = max(1, min(ch, h - cy))
    else:
        cx, cy, cw, ch = 0, 0, w, h
    if zoom < 1:
        zoom = 1
    ow, oh = cw * zoom, ch * zoom
    out = bytearray(ow * oh * 3)
    for y in range(ch):
        src = rgb[(cy + y) * w * 3 + cx * 3:(cy + y) * w * 3 + (cx + cw) * 3]
        row = bytearray()
        for x in range(cw):
            px = src[x * 3:x * 3 + 3]
            row += px * zoom
        for k in range(zoom):
            out[(y * zoom + k) * ow * 3:(y * zoom + k) * ow * 3 + ow * 3] = row
    return ow, oh, bytes(out)


def connect(port):
    s = socket.create_connection((HOST, port), timeout=30)
    banner = recv_exact(s, 12)
    s.sendall(b"RFB 003.008\n")
    nsec = recv_exact(s, 1)[0]
    if nsec:
        recv_exact(s, nsec)
    s.sendall(b"\x01")
    if banner[5:8] >= b"008":
        if struct.unpack(">I", recv_exact(s, 4))[0] != 0:
            raise IOError("auth")
    s.sendall(b"\x01")  # shared
    init = recv_exact(s, 24)
    w, h = struct.unpack(">HH", init[:4])
    name_len = struct.unpack(">I", init[20:24])[0]
    name = recv_exact(s, name_len)
    print("server: %dx%d %s" % (w, h, name.decode("latin1")))
    pf = struct.pack(">BBBBHHHBBBiii", 32, 32, 0, 1, 255, 255, 255, 16, 8, 0, 3, 3, 3)
    s.sendall(struct.pack(">B", 0) + b"\x00" * 3 + pf)
    return s, w, h


def send_pointer(s, x, y, mask=0):
    s.sendall(struct.pack(">BBHH", 5, mask, x, y))


def click(s, x, y):
    send_pointer(s, x, y, 0)
    time.sleep(0.12)
    send_pointer(s, x, y, 1)
    time.sleep(0.08)
    send_pointer(s, x, y, 0)
    time.sleep(0.12)


def fetch_frame(s, w, h):
    s.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, w, h))
    rects = []
    while True:
        msg = recv_exact(s, 1)
        if msg[0] != 0:
            if msg[0] == 2:
                recv_exact(s, 8)
            continue
        recv_exact(s, 1)
        nr = struct.unpack(">H", recv_exact(s, 2))[0]
        for _ in range(nr):
            hdr = recv_exact(s, 12)
            rx, ry, rw, rh, enc = struct.unpack(">HHHHi", hdr)
            if enc == 0:
                pix = recv_exact(s, rw * rh * 4)
                rects.append((rx, ry, rw, rh, pix))
            else:
                raise IOError("enc %d unsupported" % enc)
        break
    fb = bytearray(w * h * 3)
    for rx, ry, rw, rh, pix in rects:
        for j in range(rh):
            row = pix[j * rw * 4:(j + 1) * rw * 4]
            o = ((ry + j) * w + rx) * 3
            fb[o:o + rw * 3] = bytes(
                b for i in range(rw) for b in (row[i * 4 + 2], row[i * 4 + 1], row[i * 4]))
    return bytes(fb)


def main():
    args = sys.argv[1:]
    port = PORT
    out = None
    clicks = []
    moves = []
    crop = None
    zoom = 1
    wait = 0.6
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--port":
            port = int(args[i + 1]); i += 2
        elif a == "--click":
            x, y = args[i + 1].split(","); clicks.append((int(x), int(y))); i += 2
        elif a == "--dblclick":
            x, y = args[i + 1].split(","); clicks.append((int(x), int(y), True)); i += 2
        elif a == "--move":
            x, y = args[i + 1].split(","); moves.append((int(x), int(y))); i += 2
        elif a == "--crop":
            crop = tuple(int(v) for v in args[i + 1].split(",")); i += 2
        elif a == "--zoom":
            zoom = int(args[i + 1]); i += 2
        elif a == "--wait":
            wait = float(args[i + 1]); i += 2
        else:
            out = a; i += 1
    if out is None:
        print("usage: vncgrab.py [--click X,Y] [--dblclick X,Y] [--move X,Y] "
              "[--crop X,Y,W,H] [--zoom K] [--wait SEC] out.png")
        sys.exit(2)

    s, w, h = connect(port)
    for x, y in moves:
        send_pointer(s, x, y, 0)
        time.sleep(0.12)
    for c in clicks:
        if len(c) == 3:
            click(s, c[0], c[1])
            time.sleep(0.10)
            click(s, c[0], c[1])
        else:
            click(s, c[0], c[1])
        time.sleep(0.2)
    if clicks or moves:
        time.sleep(wait)
    rgb = fetch_frame(s, w, h)
    s.close()
    ow, oh, rgb = crop_zoom(w, h, rgb, crop, zoom)
    png_write(out, ow, oh, rgb)
    print("saved %s (%dx%d)" % (out, ow, oh))


main()
