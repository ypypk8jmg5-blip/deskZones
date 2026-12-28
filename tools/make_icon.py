"""src/app.ico 를 만든다. 그림: Microsoft Fluent UI System Icons "Board" 24 filled (MIT)."""
import pathlib, re, struct, sys, zlib

PATH = ("M11.5 21H6.25C4.45507 21 3 19.5449 3 17.75V9.5H11.5V21ZM21 17.75C21 19.5449 19.5449 21 17.75 21H13V16H21V17.75Z"
        "M17.75 3C19.5449 3 21 4.45507 21 6.25V14.5H13V3H17.75ZM11.5 8H3V6.25C3 4.45507 4.45507 3 6.25 3H11.5V8Z")
COLOR = (0x37, 0x8A, 0xDD)  # 밝은/어두운 작업 표시줄 모두에서 보이는 중간 파랑
SIZES = (16, 20, 24, 32, 40, 48, 64, 256)
LEFT, SPAN = 2.5, 19.0      # 원본 24칸 중 여백을 줄여 잘라 쓰는 범위


def polygons():
    out, pts, cur = [], [], (0.0, 0.0)
    for cmd, args in re.findall(r"([MHVCZ])([^MHVCZ]*)", PATH):
        n = [float(v) for v in re.findall(r"[\d.]+", args)]
        if cmd == "M":
            cur = (n[0], n[1]); pts = [cur]
        elif cmd == "H":
            cur = (n[0], cur[1]); pts.append(cur)
        elif cmd == "V":
            cur = (cur[0], n[0]); pts.append(cur)
        elif cmd == "C":
            p = [cur, (n[0], n[1]), (n[2], n[3]), (n[4], n[5])]
            for i in range(1, 17):
                t = i / 16; k = ((1-t)**3, 3*t*(1-t)**2, 3*t*t*(1-t), t**3)
                pts.append(tuple(sum(k[j]*p[j][a] for j in range(4)) for a in (0, 1)))
            cur = p[3]
        else:
            out.append(pts)
    return out


def coverage(size, polys, ss=8):
    """가로는 정확한 구간 길이, 세로는 ss 줄 표본으로 픽셀별 채움 비율을 구한다."""
    cov = [[0.0] * size for _ in range(size)]
    for row in range(size * ss):
        y = LEFT + (row + 0.5) / (size * ss) * SPAN
        for poly in polys:
            xs = sorted(x0 + (y - y0) * (x1 - x0) / (y1 - y0)
                        for (x0, y0), (x1, y1) in zip(poly, poly[1:] + poly[:1]) if (y0 <= y) != (y1 <= y))
            for a, b in zip(xs[::2], xs[1::2]):
                a, b = (a - LEFT) / SPAN * size, (b - LEFT) / SPAN * size
                for x in range(max(0, int(a)), min(size, int(b) + 1)):
                    cov[row // ss][x] += max(0.0, min(b, x + 1) - max(a, x)) / ss
    return cov


def png(size, cov):
    raw = b"".join(b"\0" + b"".join(bytes((*COLOR, min(255, round(c * 255)))) for c in r) for r in cov)
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def bmp(size, cov):
    b, g, r = COLOR[2], COLOR[1], COLOR[0]
    px = b"".join(bytes((b, g, r, min(255, round(c * 255)))) for row in reversed(cov) for c in row)
    mask = b"\0" * (((size + 31) // 32) * 4 * size)
    return struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, len(px), 0, 0, 0, 0) + px + mask


polys = polygons()
images = []
for s in SIZES:
    cov = coverage(s, polys)
    images.append((s, png(s, cov) if s == 256 else bmp(s, cov)))
    if len(sys.argv) > 1:  # 미리보기 PNG 를 저장할 폴더
        (pathlib.Path(sys.argv[1]) / f"icon{s}.png").write_bytes(png(s, cov))
offset, head, body = 6 + 16 * len(images), struct.pack("<HHH", 0, 1, len(images)), b""
for s, data in images:
    head += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(data), offset + len(body))
    body += data
target = pathlib.Path(__file__).resolve().parent.parent / "src" / "app.ico"
target.write_bytes(head + body)
print(target, len(head + body), "bytes")
