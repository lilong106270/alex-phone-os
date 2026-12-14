#!/usr/bin/env python3
"""web-test-site.py - NET-S3 controlled test pages.

A tiny static site on :8130 whose pages exercise exactly
what the guest's minimal browser implements: a <title>,
Chinese paragraphs, HTML entities (named + decimal + hex),
an <img> placeholder, navigable / non-navigable links,
relative and multi-hop redirects, <br>, <li>, skipped
<script>/<style> content, one codepoint outside the guest
font (counted as a miss), and enough paragraphs to scroll.

Routes:
  /index.html  page 1 (links, entities, img, scroll fill)
  /page2.html  page 2 (list, <br>, link back)
  /demo.png    WEB-S2 known-pattern PNG (quadrants+gradient)
  /demo.jpg    JPEG-S1 known-pattern JPEG (four quadrants)
  /demo-prog.jpg  PJPEG-S1 same pattern, progressive SOF2
  /demo-arith.jpg JPEG-S2 same pattern, arithmetic SOF9+DAC
  /redir       302 -> /page2.html (absolute-path Location)
  /hop1        302 -> hop2 (relative Location)
  /hop2        302 -> /page2.html
  /par.html    TCP-S2 parallel-fetch page: 8 images
  /parimg/N.png  per-image PNG, response delayed 300 ms so
               serial fetching costs ~8x300 ms while a
               4-connection fetch costs ~2x300 ms
  /saveimg.html  SAVEIMG-S1: three images - demo.png and
               demo.jpg (saveable) plus big.png (decodes
               fine but exceeds the guest's 128 KiB save cap)
  /webp.html   WEBP-S1: one WebP image (demo.webp)
  /demo.webp   WEBP-S1 known-pattern WebP (160x100
               quadrants + gray ramp, VP8 lossy)
  /js.html     JS-S1: one inline script - console output
               (strings, integer + float formatting), fib(25)
               timing, document.title / location.href reads,
               and 400 ms / 2000 ms setTimeout callbacks
  /jsnav.html  JS-S1: a script that sets location.href to
               page2.html (relative) - the guest must land
               on the second page
  /jsloop.html JS-S1: console.log then while(1){} - the
               guest's interrupt budget must cut it, report
               it, and still finish the load
  /jsext.html  JS-S1: external script, an inline script
               after it, a 404 script, and a final inline
               script - order + failure isolation
  /ext.js      JS-S1: the external script body
  /storage.html STORAGE-S1: Web Storage legs, phase via ?p=
  /idb.html IDB-S1: IndexedDB legs, phase via ?p=
  /canvas.html CANVAS-S1: Canvas 2D combination picture
  /canvas2.html CANVAS-S2: gradients/patterns/clip/
               ImageData/PNG export
  /svg.html    SVG-S1: inline SVG combination picture
  /big.png     SAVEIMG-S1 oversize fixture: 280x200 RGB of
               deterministic hash noise (~168 KB served -
               above the 128 KiB save cap, below the 256 KiB
               fetch cap)
  /sticky      COOKIE-S1: sets sess=alex-s1 on the first
               visit, echoes it once the guest sends it
  /settemp     COOKIE-S1: sets temp + old (Max-Age=3600)
  /expire      COOKIE-S1: kills temp (Max-Age=0) and old
               (Expires in the past)
  /echo        COOKIE-S1: reports which of the tracked
               cookies arrived with the request
  /form.html   FORMS-S1: a GET search form (text + hidden
               + textarea + submit) and a POST login form
               (text + password + hidden token + checkbox
               + read-only select + submit)
  /search      FORMS-S1: echoes the decoded q parameter;
               the request log keeps the RAW query string,
               the host-side encoding evidence
  /login       FORMS-S1 (POST only): alex/phoneos with
               token tok123 earns Set-Cookie auth=alex-ok
               and a 302 to /welcome; anything else gets
               the failure page and no cookie. The request
               log records the raw POST body verbatim.
  /welcome     FORMS-S1: greets alex when the auth cookie
               arrives, says 未登录 otherwise
  /form2.html  FORMS-S2: one POST form - two selects
               (one with a selected + a disabled option
               and a text-valued option, one with ten
               options), two radio groups, a checkbox, a
               readonly and a disabled text field, a
               disabled checked checkbox, a named submit;
               a script counts change events into #out
               and a #setbtn paragraph drives selectedIndex
               / value / checked writes whose readbacks
               land in #out2
  /fecho       FORMS-S2 (POST only): logs the raw body
               verbatim (like /login) and returns a page
               listing the decoded pairs in order
  anything else: 404 with a tiny page

Every request is logged (`WEBTEST GET <path> -> <status>`)
to argv[1] as host-side evidence for ui-drive's web mode.

Usage: web-test-site.py [logpath] [port]
"""
import base64
import os
import struct
import sys
import time
import urllib.parse
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOGPATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "logs", "parallel-web-site.log")
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8130

_CN = ["零", "一", "二", "三", "四", "五", "六", "七", "八", "九"]


def cn(n):
    if n < 10:
        return _CN[n]
    if n < 20:
        return "十" + (_CN[n - 10] if n > 10 else "")
    return _CN[n // 10] + "十" + (_CN[n % 10] if n % 10 else "")


SCROLL = "\n".join(f"<p>滚动行{cn(i)}</p>" for i in range(1, 41))

INDEX = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>测试页 · Alex 浏览器</title>
<style>body {{ color: red; }}</style>
<script>var hidden = "脚本内容不应出现";</script>
</head>
<body>
<h1>欢迎来到测试页</h1>
<p>这是第一段中文内容，用来验证标题与正文的逐字渲染。</p>
<p>实体演示：5 &lt; 6 &amp; 7 &gt; 2，&#65;&#66; &#x43;。</p>
<p>引号实体：&quot;你好&quot; 与 &apos;世界&apos;。</p>
<p>生僻字演示：龘。此字不在字库，显示为圆点并计数。</p>
<img src="demo.png" alt="示意图">
<img src="demo.jpg" alt="JPEG 图">
<img src="demo-prog.jpg" alt="渐进图">
<img src="demo-arith.jpg" alt="算术图">
<p><a href="page2.html">跳转到第二页</a></p>
<p><a href="redir">重定向到第二页</a></p>
<p><a href="https://example.com/">外部安全链接</a></p>
<p><a href="#top">页内锚点</a></p>
{SCROLL}
<p>尾行：已经滚动到底部了。</p>
</body>
</html>
"""

PAGE2 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>第二页</title>
</head>
<body>
<h1>这是第二页</h1>
<p>这里是第二页的正文。</p>
<ul>
<li>列表第一项</li>
<li>列表第二项</li>
</ul>
<p>第二行<br>换行后的文字。</p>
<p><a href="index.html">回到第一页</a></p>
</body>
</html>
"""

STYLE = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>样式页</title>
<link rel="stylesheet" href="never.css">
<style>
h2 { color: #e11d48; }
.center { text-align: center; }
.big { font-size: 72px; }
.bold { font-weight: bold; }
.gone { display: none; }
.box { background-color: #1d4ed8; color: #ffffff; }
.spaced { margin-top: 40px; margin-bottom: 24px; line-height: 2; }
#special { color: #16a34a; }
#special2 { color: #2563eb; }
.warm { color: #ea580c; }
.grp1, .grp2 { color: #0891b2; }
</style>
</head>
<body>
<h1>样式测试</h1>
<h2>彩色标题</h2>
<p class="center">居中段落文字</p>
<p class="big">大字号段</p>
<p class="bold">粗体对比文字</p>
<p>粗体对比文字</p>
<p class="box">背景色块段落</p>
<p id="special" class="warm">编号选择器段落</p>
<p id="special2" style="color: #9333ea">内联样式段落</p>
<p class="grp1">分组一</p>
<p class="grp2">分组二</p>
<p class="gone">隐藏段落不应出现</p>
<p class="spaced">行距与边距段落</p>
<p>普通收尾段落</p>
</body>
</html>
"""

NOTFOUND = """<!DOCTYPE html>
<html><head><title>404</title></head>
<body><p>页面不存在</p></body></html>
"""


def _demo_png():
    """WEB-S2 known-pattern image, 240x160 RGB: four solid
    quadrants (red / green / blue / yellow) over a horizontal
    grayscale gradient strip. Built by hand so the drive can
    assert exact source colors at the quadrant centers."""
    def chunk(typ, data):
        c = struct.pack(">I", len(data)) + typ + data
        return c + struct.pack(
            ">I", zlib.crc32(typ + data) & 0xFFFFFFFF)

    raw = bytearray()
    for y in range(160):
        raw.append(0)
        for x in range(240):
            if y < 60:
                px = (255, 0, 0) if x < 120 else (0, 200, 0)
            elif y < 120:
                px = (0, 0, 255) if x < 120 else (255, 215, 0)
            else:
                v = x * 255 // 239
                px = (v, v, v)
            raw += bytes(px)
    png = bytearray(b"\x89PNG\r\n\x1a\n")
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", 240, 160,
                                       8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw)))
    png += chunk(b"IEND", b"")
    return bytes(png)


DEMO_PNG = _demo_png()

# WEBP-S1 known-pattern image: 160x100 four-quadrant
# pattern (red/green/blue/yellow) with a gray ramp band
# across the middle, encoded by Pillow (quality=88) in
# tools/gen-webp-tests.py and embedded here as base64;
# bytes are served verbatim.
DEMO_WEBP = base64.b64decode(
    "UklGRk4BAABXRUJQVlA4IEIBAAAQEgCdASqgAGQAPj0ei0OiIaEV/YwAIAPEsbdur3jS"
    "n4B+Ju1r8A/DD9nf9jyAXYD9gLVn/QPxVu/+7AP8B2f+n32o+gSf2PbDFUzzfmAQrd73"
    "txsO98gIAz8hqxc55IeNHsPOrw0S9oZI/78ri2QXNRrPKaBO3uP/2/iQE+BnzaQyIbH9"
    "NNkeIjBlpCLVwkSU+jUhDtSKpQAA/vIjXVtORhmrMzV1lJxVv/fSk3ANv17A/uqYwADa"
    "4XX/zXCgGtex+n6gUwcERtr+H8t4cHCh0OganXKDIe5kX8jXIcTFtNlpoebmGwUpdWnC"
    "wuTv70N1VToIlMHw5KL5xrtLOSZn0a7d//ynz/xHwzeSG/oY4RYcZ5YpGhXkURh0/S+i"
    "KU//qnwqfRsIMz1fVzdTLmwGON6emAJMOTSALcPABiQj4AAA")

# WEBP-S2 fixture images (160x100 each), produced by
# tools/gen-webp2-tests.py and embedded as base64;
# bytes are served verbatim. lossless2.webp is a VP8L
# still (four exact color blocks over a gray ramp);
# alpha2.webp is a lossy still with an ALPH chunk:
# left third opaque red, middle third green at
# alpha 128, right third fully transparent.
LOSSLESS2_WEBP = base64.b64decode(
    "UklGRoIAAABXRUJQVlA4THUAAAAvn8AYAE0YbdtGLU3/PzloGo7o/wREVt6DnOSTLICE8H+9"
    "GNH/VABFjaQwxynBKm6QhZ32LQSBIKGMM+YY45EJQyymeE4RxAu1bdsw0uq0KT/ogWn6As5l"
    "33+iBCIQUpvL7mSWWbbpwv3299XH4ek47lvffwAA")
ALPHA2_WEBP = base64.b64decode(
    "UklGRiYBAABXRUJQVlA4WAoAAAAQAAAAnwAAYwAAQUxQSCMAAAABFyAQSFKffI2ICAeFbCRB"
    "y7M+h/iDjsJF9H8Cgudhi//dAABWUDgg3AAAADANAJ0BKqAAZAA+KRKIQqGhIRN8RIAYAoSy"
    "t3C5RfVvyv8ANM1+AH7Hf3KnAfwD8QPn/zf+fJboB/gOsA/QDg/wEimrtI5c0jV53OLbAEWC"
    "zMGXkdlsw2hECSNQjfCe5izfa/krAp6++yrnBoVBtsKbgAD+/lqClcCfGj+1dkZH5s4DH/us"
    "75OL/1sP180aDPNx/WQ4kaNhJ+ZFM3rQGil/sfCoVLCahUf+x8Kj/4LCbQblTQbckTSeakFJ"
    "nLm/QTI3/YFXrvxKOzm1GyxZjQAIQ456WkeL9nzAAAA=")

# JPEG-S1 known-pattern image: the same 120x80 four-quadrant
# pattern as the selftest vectors, encoded by Pillow
# (quality=90, 4:4:4) in tools/gen-jpeg-tests.py and
# embedded here as base64; bytes are served verbatim.
DEMO_JPG = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYI"
    "DAoMDAsKCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/2wBDAQMEBAUEBQkF"
    "BQkUDQsNFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQU"
    "FBQUFBT/wAARCABQAHgDAREAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQF"
    "BgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEI"
    "I0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNk"
    "ZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLD"
    "xMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEB"
    "AQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJB"
    "UQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZH"
    "SElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaan"
    "qKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oA"
    "DAMBAAIRAxEAPwDyKvyI/wBGAoAKACgAoAKACgDtfht/zEf+2f8A7NXPV6H8IfSi/wCZ"
    "N/3Mf+4Tta5z+EQoAKACgAoAKACgDxWvQP8Ad0KACgAoAKACgAoA7X4bf8xH/tn/AOzV"
    "z1eh/CH0ov8AmTf9zH/uE7Wuc/hEKACgAoAKACgAoA8Vr0D/AHdCgAoAKACgAoAKAO1+"
    "G3/MR/7Z/wDs1c9Xofwh9KL/AJk3/cx/7hO1rnP4RCgAoAKACgAoAKAPFa9A/wB3QoAK"
    "ACgAoAKACgDtfht/zEf+2f8A7NXPV6H8IfSi/wCZN/3Mf+4Tta5z+EQoAKACgAoAKACg"
    "DxWvQP8Ad0KACgAoAKACgAoA7X4bf8xH/tn/AOzVz1eh/CH0ov8AmTf9zH/uE7Wuc/hE"
    "KACgAoAKACgAoA+X6/1YP6FCgAoAKACgAoAKAPqf9hz/AJnX/ty/9uK/gv6U3/Ml/wC5"
    "j/3AfpHB3/MR/wBu/wDtx9T1/BZ+kBQAUAFABQAUAFAH5Y1/vQfzeFABQAUAFABQAUAf"
    "U/7Dn/M6/wDbl/7cV/Bf0pv+ZL/3Mf8AuA/SODv+Yj/t3/24+p6/gs/SAoAKACgAoAKA"
    "CgD8sa/3oP5vCgAoAKACgAoAKAPqf9hz/mdf+3L/ANuK/gv6U3/Ml/7mP/cB+kcHf8xH"
    "/bv/ALcfU9fwWfpAUAFABQAUAFABQB+WNf70H83hQAUAFABQAUAFAH1P+w5/zOv/AG5f"
    "+3FfwX9Kb/mS/wDcx/7gP0jg7/mI/wC3f/bj6nr+Cz9ICgAoAKACgAoAKAPyxr/eg/m8"
    "KACgAoAKACgAoA+p/wBhz/mdf+3L/wBuK/gv6U3/ADJf+5j/ANwH6Rwd/wAxH/bv/tx9"
    "T1/BZ+kBQAUAFABQAUAFAH//2Q==")

# PJPEG-S1 known-pattern image: the same 120x80 four-quadrant
# pattern, encoded by Pillow as a progressive (SOF2) JPEG
# (quality=90, 4:4:4) in tools/gen-jpeg-tests.py and
# embedded here as base64; bytes are served verbatim.
DEMO_PROG = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYI"
    "DAoMDAsKCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/2wBDAQMEBAUEBQkF"
    "BQkUDQsNFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQU"
    "FBQUFBT/wgARCABQAHgDAREAAhEBAxEB/8QAGAABAQEBAQAAAAAAAAAAAAAAAAcFBgj/"
    "xAAZAQEBAAMBAAAAAAAAAAAAAAAABwMGCAT/2gAMAwEAAhADEAAAAeQ1DowAADbxwfax"
    "wgAADivR3eAABt44PtY4QAABxXo7vAAA28cH2scIAAA4r0d3gAAbeOD7WOEAAAcV6O7w"
    "AANvHB9rHCAAAJf1ZQwAAKpBdkqcF2QAADyx3pNwAAKpBdkqcF2QAADyx3pNwAAKpBdk"
    "qcF2QAADyx3pNwAAKpBdkqcF2QAADyx3pNwAAKpBdkqcF2QAAD//xAAXEAEBAQEAAAAA"
    "AAAAAAAAAAAwBQYg/9oACAEBAAEFAu5rzXmvNea+HfDvh3w74cP/xAAdEQABAwUBAAAA"
    "AAAAAAAAAAAwBQdDRIGDwcIg/9oACAEDAQE/Afbo0eTg7o0eTg7o0eTg7o0eTg7o0eTg"
    "6PJbZ0eS2zo8ltnR5LbOjyW2D//EABoRAAEFAQAAAAAAAAAAAAAAADACB0SDwiD/2gAI"
    "AQIBAT8B7UdR1HUdR3ThWYO6cKzB3ThWYO6cKzB3ThWYB//EABoQAAEFAQAAAAAAAAAA"
    "AAAAADADBIGCwiD/2gAIAQEABj8C7Ug6kHUg6kHUg72mjvaaO9po72mjvaaB/8QAGBAA"
    "AwEBAAAAAAAAAAAAAAAAMIHwIGD/2gAIAQEAAT8h3BngzwZ4M8HycRER/9oADAMBAAIA"
    "AwAAABDbbbP/AP8A/tttn/8A/wD222z/AP8A/wC222f/AP8A/bbbP/8A/wDtttlttttt"
    "tstttttttlttttttstttttttltttv//EABQRAQAAAAAAAAAAAAAAAAAAAHD/2gAIAQMB"
    "AT8QFkRESIiI/8QAFxEBAQEBAAAAAAAAAAAAAAAAQTAgYP/aAAgBAgEBPxDZubm5ueTE"
    "REf/xAAUEAEAAAAAAAAAAAAAAAAAAABw/9oACAEBAAE/EBbMzM7u7v/Z")

# JPEG-S2 known-pattern image: the same 120x80 four-quadrant
# pattern, encoded by cjpeg -arithmetic (SOF9 + DAC,
# quality=90, 4:4:4) in tools/gen-jpeg-tests.py and
# embedded here as base64; bytes are served verbatim.
DEMO_ARITH = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYI"
    "DAoMDAsKCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/2wBDAQMEBAUEBQkF"
    "BQkUDQsNFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQU"
    "FBQUFBT/yQARCABQAHgDAREAAhEBAxEB/8wACgAQEAUBEBEF/9oADAMBAAIRAxEAPwD/"
    "ALkX9SHhgS6hJX67tcNUpyGlP9Ibu27lBoP/AHVYtngE2ofW1ImP5R1LjtJBjR/jPTmC"
    "GIwSzKuuRGVCQcSj7c1GUnsLEthlF4kvoz2xLlQwCtplbvbo92rnWfTi4JOtuWzZlK97"
    "l9PE7iuoQv7n0tMlEHvrG+YggSUxKHtjpfxJ8b73TmTtqXQDLVBA1otpxRNmXln4f98x"
    "gRVN2JFXNO9+7fhMWJkQXWP5JrMQeTEaIpRCcaH0cOrTINQhrg4v+zy8/wAX7KcBBM6w"
    "E4Z28msaFO2LNDP4WTQ8JmQEi4F8eUbmA3hDLOleUiBlJO+yS01eL+RUai5nzPlEi+6A"
    "1pTekw1i/gl1JrANh0IbPe/ZizhR5rTZEVKPfb2qbhtPyw92QP/Z")

def _par_png(i):
    """TCP-S2 known-pattern image i (120x80): four quadrants
    whose colors are a function of the index, so the drive
    can tell the eight images apart pixel-wise."""
    def chunk(typ, data):
        c = struct.pack(">I", len(data)) + typ + data
        return c + struct.pack(
            ">I", zlib.crc32(typ + data) & 0xFFFFFFFF)

    tl = (255, 32 * i, 0)
    tr = (0, 255, 32 * i)
    bl = (32 * i, 0, 255)
    br = (200, 200, 200)
    raw = bytearray()
    for y in range(80):
        raw.append(0)
        for x in range(120):
            if y < 40:
                px = tl if x < 60 else tr
            else:
                px = bl if x < 60 else br
            raw += bytes(px)
    png = bytearray(b"\x89PNG\r\n\x1a\n")
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", 120, 80,
                                       8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw)))
    png += chunk(b"IEND", b"")
    return bytes(png)


PAR_PNGS = [_par_png(i) for i in range(8)]

PAR = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>并行页</title>
</head>
<body>
<h1>并行取图测试页</h1>
<p>本页有八张图，每张在服务器侧延迟应答。</p>
""" + "\n".join(
    f'<img src="parimg/{i}.png" alt="图{i}">'
    for i in range(8)) + """
<p>八张图到齐。</p>
</body>
</html>
"""

# CONN-S1 route: six same-origin images, no artificial
# delay - the conn drive mode counts the guest<->proxy
# connections this page costs (pooled: the document's
# connection plus one per parallel lane; baseline: one
# per request).
CIMGS = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>连接复用页</title>
</head>
<body>
<h1>连接复用测试页</h1>
<p>本页有六张同源图。</p>
""" + "\n".join(
    f'<img src="cimg/{i}.png" alt="图{i}">'
    for i in range(6)) + """
<p>六张图到齐。</p>
</body>
</html>
"""

# COOKIE-S1 routes: a tiny stateful corner of the site.
# /sticky sets sess on the first visit (page says so) and
# echoes it once the guest sends it back; /settemp sets
# two short-lived cookies; /expire kills both (Max-Age=0
# and a past Expires); /echo reports, per tracked name,
# exactly which cookies arrived with the request. The
# handler logs the received Cookie header for these
# routes as host-side evidence.
STICKY_NONE = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>会话页</title>
</head>
<body>
<h1>会话测试</h1>
<p>状态 无cookie</p>
<p>已下发 sess</p>
</body>
</html>
"""

STICKY_HAVE = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>会话页</title>
</head>
<body>
<h1>会话测试</h1>
<p>状态 已带cookie</p>
<p>回显 sess=alex-s1</p>
</body>
</html>
"""

SETTEMP = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>设值页</title>
</head>
<body>
<h1>设值测试</h1>
<p>已下发 temp 与 old</p>
</body>
</html>
"""

EXPIRE = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>过期页</title>
</head>
<body>
<h1>过期测试</h1>
<p>已过期 temp 与 old</p>
</body>
</html>
"""

ECHO_NAMES = ("sess", "temp", "old", "plainck", "secck")


def _echo_page(cks):
    lines = []
    for name in ECHO_NAMES:
        if name in cks:
            lines.append(f"<p>收到 {name} {cks[name]}</p>")
        else:
            lines.append(f"<p>未收到 {name}</p>")
    return """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>回显页</title>
</head>
<body>
<h1>回显测试</h1>
""" + "\n".join(lines) + """
</body>
</html>
"""


# FORMS-S1 pages. The form page's control order is part of
# the contract (the drive asserts the guest's field table
# and text dump line by line): search form = q(text),
# from(hidden), note(textarea), submit; login form =
# user(text), pass(password), token(hidden),
# remember(checkbox, label = the text node after it),
# city(select, first option 无锡/wx), submit.
FORM = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>表单页</title>
</head>
<body>
<h1>表单测试</h1>
<h2>搜索表单</h2>
<form action="/search" method="get">
<p>关键词</p>
<input type="text" name="q" placeholder="输入关键词">
<input type="hidden" name="from" value="表单">
<p>备注</p>
<textarea name="note">hello</textarea>
<input type="submit" value="搜索">
</form>
<h2>登录表单</h2>
<form action="/login" method="post">
<p>用户名</p>
<input type="text" name="user">
<p>密码</p>
<input type="password" name="pass">
<input type="hidden" name="token" value="tok123">
<input type="checkbox" name="remember" value="yes">记住我
<p>城市</p>
<select name="city"><option value="wx">无锡</option><option value="sh">上海</option></select>
<input type="submit" value="登录">
</form>
</body>
</html>
"""


# FORMS-S2 page. Control order is the contract, as with
# FORM: city select (wx / sh / bj-disabled / 苏州 selected
# with NO value attr, so its submitted value is its
# text), color select (ten options r..t), size radios
# (s / m checked / l), ship radios (kd / zt, none
# checked), agree checkbox, inv readonly text, coupon
# disabled text, vip disabled checked checkbox, go
# submit. The script counts change events into #out and
# #setbtn performs the JS-write leg (selectedIndex,
# select value, radio checked) with readbacks in #out2.
FORM2 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>表单二页</title>
</head>
<body>
<h1>表单二测试</h1>
<p id="out">CHG 0</p>
<p id="out2">SET -</p>
<p id="setbtn">JSSET</p>
<form action="/fecho" method="post">
<p>城市</p>
<select name="city" id="fcity"><option value="wx">无锡</option><option value="sh">上海</option><option value="bj" disabled>北京</option><option selected>苏州</option></select>
<p>颜色</p>
<select name="color" id="fcolor"><option value="r">红</option><option value="o">橙</option><option value="y">黄</option><option value="g">绿</option><option value="c">青</option><option value="b">蓝</option><option value="p">紫</option><option value="k">黑</option><option value="w">白</option><option value="t">茶</option></select>
<p>大小</p>
<input type="radio" name="size" id="sz1" value="s">小号
<input type="radio" name="size" id="sz2" value="m" checked>中号
<input type="radio" name="size" id="sz3" value="l">大号
<p>方式</p>
<input type="radio" name="ship" id="sh1" value="kd">送货
<input type="radio" name="ship" id="sh2" value="zt">自提
<p>同意</p>
<input type="checkbox" name="agree" id="fag" value="yes">同意
<p>单号</p>
<input type="text" name="inv" value="INV-7" readonly>
<p>礼品码</p>
<input type="text" name="coupon" value="CODE9" disabled>
<input type="checkbox" name="vip" value="1" checked disabled>会员
<input type="submit" name="go" value="提交">
</form>
<script>
var nch = 0;
function bump(tag, v) {
  nch++;
  document.getElementById("out").textContent =
    "CHG " + nch + " " + tag + "=" + v;
}
var c = document.getElementById("fcity");
c.addEventListener("change", function () {
  bump("city", c.value + ":" + c.selectedIndex);
});
var cl = document.getElementById("fcolor");
cl.addEventListener("change", function () {
  bump("color", cl.value + ":" + cl.selectedIndex);
});
var ag = document.getElementById("fag");
ag.addEventListener("change", function () {
  bump("agree", ag.checked ? "1" : "0");
});
var sz1 = document.getElementById("sz1");
var sz2 = document.getElementById("sz2");
var sz3 = document.getElementById("sz3");
function szchg(r) {
  r.addEventListener("change", function () {
    bump("size", r.value);
  });
}
szchg(sz1); szchg(sz2); szchg(sz3);
var sh1 = document.getElementById("sh1");
sh1.addEventListener("change", function () {
  bump("ship", sh1.value);
});
document.getElementById("setbtn").addEventListener(
  "click", function () {
    c.selectedIndex = 0;
    cl.value = "b";
    sz3.checked = true;
    document.getElementById("out2").textContent =
      "SET city=" + c.value + ":" + c.selectedIndex +
      " color=" + cl.value + ":" + cl.selectedIndex +
      " m=" + (sz2.checked ? "1" : "0") +
      " l=" + (sz3.checked ? "1" : "0");
  });
</script>
</body>
</html>
"""


def _fecho_page(body):
    pairs = urllib.parse.parse_qsl(body,
                                   keep_blank_values=True)
    lines = [f"<p>{n} {v}</p>" for n, v in pairs]
    return """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>表单回显</title>
</head>
<body>
<h1>表单回显</h1>
""" + "\n".join(lines) + """
</body>
</html>
"""


def _search_page(q):
    esc = (q.replace("&", "&amp;").replace("<", "&lt;")
           .replace(">", "&gt;"))
    return """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>结果页</title>
</head>
<body>
<h1>搜索结果</h1>
<p>搜索词 """ + esc + """</p>
</body>
</html>
"""


LOGIN_FAIL = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>登录失败</title>
</head>
<body>
<h1>登录失败</h1>
<p>密码错误</p>
</body>
</html>
"""

WELCOME_IN = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>欢迎页</title>
</head>
<body>
<h1>欢迎你 alex</h1>
<p>已登录状态</p>
</body>
</html>
"""

WELCOME_OUT = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>欢迎页</title>
</head>
<body>
<h1>欢迎页</h1>
<p>未登录</p>
</body>
</html>
"""

SAVEIMG = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>存图测试页</title>
</head>
<body>
<h1>存图测试</h1>
<p>点图片选中，再点存图按钮保存到相册。</p>
<img src="demo.png" alt="示意图">
<img src="demo.jpg" alt="JPEG 图">
<img src="big.png" alt="大图">
<p>存图测试结束。</p>
</body>
</html>
"""

WEBP = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>WebP 测试页</title>
</head>
<body>
<h1>WebP 测试</h1>
<p>下面是一张 WebP 图片。</p>
<img src="demo.webp" alt="WebP 图">
<p>WebP 测试结束。</p>
</body>
</html>
"""

WEBP2 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>WebP2 测试页</title>
</head>
<body>
<h1>WebP2 测试</h1>
<p>下面是无损 WebP 图片。</p>
<img src="lossless2.webp" alt="无损图">
<p>下面是透明 WebP 图片。</p>
<img src="alpha2.webp" alt="透明图">
<p>WebP2 测试结束。</p>
</body>
</html>
"""


JSMAIN = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>JS 测试页</title>
</head>
<body>
<h1>脚本测试</h1>
<p>脚本前的段落。</p>
<script>
console.log("hello js");
console.log("sum=" + (1 + 2));
console.log("float=" + (0.1 + 0.2));
console.log("pi=" + Math.PI);
console.log("title=" + document.title);
console.log("href=" + location.href);
function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
var t0 = Date.now();
var r = fib(25);
console.log("fib25 r=" + r + " ms=" + (Date.now() - t0));
setTimeout(function () { console.log("timer400 fired"); }, 400);
setTimeout(function () { console.log("timer2000 fired"); }, 2000);
</script>
<p>脚本后的段落。</p>
</body>
</html>
"""

JSNAV = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>跳转页</title>
</head>
<body>
<h1>脚本跳转</h1>
<p>本页脚本会改地址。</p>
<script>location.href = "page2.html";</script>
</body>
</html>
"""

JSLOOP = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>死循环页</title>
</head>
<body>
<h1>死循环测试</h1>
<p>环前段落</p>
<script>console.log("loop start"); while (1) { }</script>
<p>环后段落</p>
</body>
</html>
"""

JSEXT = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>外链页</title>
</head>
<body>
<h1>外链脚本测试</h1>
<script src="ext.js"></script>
<script>console.log("inline after ext");</script>
<script src="nope.js"></script>
<script>console.log("after 404 ok");</script>
<p>外链页正文</p>
</body>
</html>
"""

EXT_JS = 'console.log("ext script ran x=" + (6 * 7));\n'

JSDOM = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>DOM 测试页</title>
<style>#box{background-color:#1d4ed8}</style>
</head>
<body>
<h1>DOM 测试</h1>
<p id="msg">原始文本</p>
<div id="host"></div>
<p><button id="btn">计数</button> <span id="count">0</span></p>
<div id="box">色块</div>
<form method="post" action="/domform">
<p><input type="text" id="qf" name="q" value=""> <input type="submit" value="提交"></p>
</form>
<script>
var m = document.getElementById("msg");
console.log("byid=" + (m ? m.tagName : "null"));
console.log("old=" + m.textContent);
m.textContent = "脚本改过的文本";
console.log("new=" + m.textContent);
var host = document.getElementById("host");
host.innerHTML = '<p>注入的段落 <a href="page2.html">去第二页</a></p>';
console.log("host=" + host.innerHTML);
console.log("pcount=" + document.querySelectorAll("p").length);
console.log("qs=" + document.querySelector("#msg").textContent);
var box = document.getElementById("box");
box.style.backgroundColor = "#22c55e";
console.log("boxbg=" + box.style.backgroundColor);
var qf = document.getElementById("qf");
qf.value = "脚本填的值";
console.log("qval=" + qf.value);
var d = document.createElement("div");
d.textContent = "新建节点文本";
document.body.appendChild(d);
console.log("created=" + d.tagName);
var c = 0;
var cnt = document.getElementById("count");
document.getElementById("btn").addEventListener("click", function () { c++; cnt.textContent = "" + c; });
</script>
</body>
</html>
"""

DOM3 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>DOM3 测试页</title>
</head>
<body>
<h1>DOM3 测试</h1>
<div id="wrap"><p id="a1" class="item hot">一段</p><p id="a2" class="item">二段</p><span id="a3" class="item hot">三段</span></div>
<div id="host2"></div>
<ul id="list"><li id="li1">项一</li><li id="li2">项二</li><li id="li3">项三</li></ul>
<div id="outer"><p><button id="inner">点我</button> <span id="bubout">未点</span></p></div>
<form method="post" action="/domform">
<p><input type="text" id="tf" name="q" value=""> <input type="checkbox" id="ck" name="agree" value="yes"> 同意 <input type="submit" value="提交"></p>
</form>
<script>
var a1 = document.getElementById("a1");
var a2 = document.getElementById("a2");
var a3 = document.getElementById("a3");
var wrap = document.getElementById("wrap");
a1.setAttribute("data-note", "n1");
console.log("attr1=" + a1.getAttribute("data-note"));
a1.setAttribute("data-note", "n2");
console.log("attr2=" + a1.getAttribute("data-note"));
a1.removeAttribute("data-note");
console.log("attr3=" + (a1.getAttribute("data-note") === null ? "null" : "bad"));
console.log("qcls=" + document.querySelectorAll(".hot").length);
console.log("qcls1=" + document.querySelector(".hot").id);
console.log("qtag1=" + document.querySelectorAll("p.hot").length);
console.log("qtag2=" + document.querySelectorAll("span.hot").length);
console.log("qtag3=" + document.querySelectorAll("p.item").length);
console.log("qtag4=" + document.querySelector("span.item").id);
console.log("elqs=" + wrap.querySelector("span").id);
console.log("elqsa=" + wrap.querySelectorAll(".item").length);
console.log("elqs2=" + (wrap.querySelector("#a2") === a2));
console.log("par=" + a1.parentElement.id);
console.log("kids=" + wrap.children.length);
console.log("kid0=" + wrap.children[0].id);
console.log("kid2=" + wrap.children[2].id);
console.log("root=" + document.documentElement.tagName);
console.log("bodyok=" + (document.body === document.querySelector("body")));
console.log("parroot=" + (document.documentElement.parentElement === null));
a2.id = "a2new";
console.log("idw=" + (document.getElementById("a2new") === a2));
console.log("idw2=" + (document.getElementById("a2") === null));
a2.title = "标题二";
console.log("titlew=" + a2.title);
console.log("titlea=" + a2.getAttribute("title"));
a2.className = "item marked";
console.log("clsnm=" + a2.className);
console.log("clsnmq=" + document.querySelectorAll(".marked").length);
var cl = a3.classList;
console.log("cl0=" + cl.contains("hot"));
cl.remove("hot");
console.log("cl1=" + cl.contains("hot"));
console.log("cl2=" + a3.className);
cl.add("hot");
console.log("cl3=" + a3.className);
console.log("cl4=" + cl.toggle("hot"));
console.log("cl5=" + cl.toggle("hot"));
console.log("cl6=" + cl.toggle("hot", true));
console.log("cl7=" + cl.toggle("hot", false));
cl.add("x1", "x2");
console.log("cl8=" + a3.className);
console.log("cl9=" + document.querySelectorAll(".x2").length);
var ck = document.getElementById("ck");
console.log("ck0=" + ck.checked);
ck.checked = true;
console.log("ck1=" + ck.checked);
var tf = document.getElementById("tf");
tf.value = "dom3";
console.log("tfv=" + tf.value);
var list = document.getElementById("list");
var li2 = document.getElementById("li2");
var rm = list.removeChild(li2);
console.log("rm=" + (rm === li2));
console.log("rmkids=" + list.children.length);
console.log("rmq=" + document.querySelectorAll("li").length);
try { list.removeChild(li2); console.log("rmerr=none"); }
catch (e) { console.log("rmerr=threw"); }
list.appendChild(li2);
console.log("rmkids2=" + list.children.length);
var host2 = document.getElementById("host2");
host2.insertAdjacentHTML("beforeend", '<p id="ib1">尾段</p>');
console.log("ia1=" + document.getElementById("ib1").textContent);
host2.insertAdjacentHTML("afterbegin", '<p id="ib0">首段</p>');
console.log("ia2=" + host2.children[0].id);
console.log("ia3=" + host2.children[1].id);
var ib1 = document.getElementById("ib1");
ib1.insertAdjacentHTML("beforebegin", '<p id="ibA">前段</p>');
ib1.insertAdjacentHTML("afterend", '<p id="ibB">后段</p>');
console.log("ia4=" + host2.children.length);
console.log("ia5=" + host2.children[1].id);
console.log("ia6=" + host2.children[3].id);
console.log("ia7=" + host2.textContent);
try { host2.insertAdjacentHTML("middle", "<p>x</p>"); console.log("iapos=none"); }
catch (e) { console.log("iapos=threw"); }
document.getElementById("inner").addEventListener("click", function () {
    console.log("bub=inner");
});
document.getElementById("outer").addEventListener("click", function (ev) {
    console.log("bub=outer target=" + ev.target.id + " cur=" + ev.currentTarget.id);
    document.getElementById("bubout").textContent = "到外层";
});
</script>
</body>
</html>
"""

JS4 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>JS4 测试页</title>
<style>
.csx { color:#334155; }
</style>
</head>
<body>
<h1>JS4 测试</h1>
<div id="mx"><span id="mid">中</span></div>
<div id="mx2"></div>
<div id="ds" data-user-name="初始" data-count-num="3">数据</div>
<p id="lg">反射</p>
<p id="cs1" style="color:#22c55e;background-color:#fedcba;font-size:40px">样式一</p>
<div id="csp" style="color:#1111ee"><p id="cs2">样式二</p></div>
<p id="cs3" class="csx">样式三</p>
<script>
console.log("ua=" + (navigator.userAgent.indexOf("AlexPhoneOS/1.0") >= 0 && navigator.userAgent.indexOf("AlexBrowser/1.0") >= 0 ? "alex" : "bad"));
console.log("nlang=" + navigator.language);
console.log("nlangs=" + navigator.languages.join(","));
console.log("nplat=" + navigator.platform);
console.log("online=" + navigator.onLine);
console.log("cores=" + navigator.hardwareConcurrency);
console.log("iw=" + innerWidth + "x" + innerHeight);
console.log("iw2=" + (window.innerWidth === innerWidth && window.innerHeight === innerHeight));
console.log("dpr=" + devicePixelRatio);
var mx = document.getElementById("mx");
var mid = document.getElementById("mid");
var nb = document.createElement("b");
nb.textContent = "新";
mx.append("甲", nb);
console.log("ap1=" + mx.textContent);
mx.prepend("头");
console.log("pp1=" + mx.textContent);
mx.append(mid);
console.log("ap2=" + mx.textContent);
console.log("mxkids=" + mx.children.length);
var mx2 = document.getElementById("mx2");
console.log("apret=" + (mx2.append("a") === undefined ? "undefined" : "bad"));
console.log("ppret=" + (mx2.prepend("b") === undefined ? "undefined" : "bad"));
console.log("mx2=" + mx2.textContent);
var ds = document.getElementById("ds");
console.log("ds1=" + ds.dataset.userName);
console.log("ds2=" + ds.dataset.countNum);
ds.dataset.userName = "新值";
console.log("ds3=" + ds.getAttribute("data-user-name"));
ds.setAttribute("data-count-num", "7");
console.log("ds4=" + ds.dataset.countNum);
ds.dataset.extraInfo = "e1";
console.log("ds5=" + ds.getAttribute("data-extra-info"));
delete ds.dataset.extraInfo;
console.log("ds6=" + (ds.getAttribute("data-extra-info") === null ? "null" : "bad"));
console.log("ds7=" + Object.keys(ds.dataset).sort().join(","));
console.log("ds8=" + ("userName" in ds.dataset));
console.log("ds9=" + ("extraInfo" in ds.dataset));
var lg = document.getElementById("lg");
lg.lang = "fr";
console.log("lg1=" + lg.getAttribute("lang"));
lg.setAttribute("lang", "de");
console.log("lg2=" + lg.lang);
lg.dir = "rtl";
console.log("lg3=" + lg.getAttribute("dir"));
var cs1 = document.getElementById("cs1");
var g1 = getComputedStyle(cs1);
console.log("gcs1=" + g1.color);
console.log("gcs2=" + g1.backgroundColor);
console.log("gcs3=" + g1.fontSize);
console.log("gcs4=" + g1.getPropertyValue("color"));
console.log("gcs5=" + g1.getPropertyValue("margin-top"));
console.log("gcs5b=" + (g1.getPropertyValue("font-family") === "" ? "empty" : "bad"));
console.log("gcs6=" + getComputedStyle(document.getElementById("cs2")).color);
console.log("gcs7=" + getComputedStyle(document.getElementById("cs2")).backgroundColor);
console.log("gcs8=" + getComputedStyle(document.getElementById("cs3")).color);
console.log("gcs9=" + getComputedStyle(mx).color);
cs1.style.color = "#0000ee";
console.log("gcs10=" + getComputedStyle(cs1).color);
</script>
</body>
</html>
"""

STYLE1 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>STYLE 测试页</title>
<style>
#a { color:#102030; background-color:#fedcba; font-size:20px; font-weight:bold; margin:10px 20px 30px 40px; padding:5px 15px; width:400px; height:90px; text-align:center; line-height:2; opacity:0.6; letter-spacing:2px; text-decoration:underline; border:3px solid #ff0000; }
#b { width:50%; margin-top:-8px; float:left; clear:both; position:relative; top:12px; left:5%; z-index:7; visibility:hidden; }
#c { font-size:10px; line-height:30px; }
#par { color:#0a141e; letter-spacing:1px; }
.d1 { display:inline-block; }
</style>
</head>
<body>
<div id="a">甲</div>
<div id="b">乙</div>
<p id="c">文</p>
<div id="par"><span id="kid">字</span></div>
<span id="d" class="d1">国</span>
<span id="e">人</span>
<script>
var A = getComputedStyle(document.getElementById("a"));
console.log("a-color=" + A.color);
console.log("a-bg=" + A.backgroundColor);
console.log("a-fs=" + A.fontSize);
console.log("a-fw=" + A.fontWeight);
console.log("a-disp=" + A.display);
console.log("a-vis=" + A.visibility);
console.log("a-op=" + A.opacity);
console.log("a-w=" + A.width);
console.log("a-h=" + A.height);
console.log("a-mg=" + A.margin);
console.log("a-mt=" + A.marginTop);
console.log("a-mr=" + A.marginRight);
console.log("a-mb=" + A.marginBottom);
console.log("a-ml=" + A.marginLeft);
console.log("a-pd=" + A.padding);
console.log("a-pt=" + A.paddingTop);
console.log("a-pr=" + A.paddingRight);
console.log("a-pb=" + A.paddingBottom);
console.log("a-pl=" + A.paddingLeft);
console.log("a-pos=" + A.position);
console.log("a-fl=" + A.cssFloat);
console.log("a-cl=" + A.clear);
console.log("a-ta=" + A.textAlign);
console.log("a-lh=" + A.lineHeight);
console.log("a-zi=" + A.zIndex);
console.log("a-td=" + A.textDecorationLine);
console.log("a-ls=" + A.letterSpacing);
console.log("a-bw=" + A.borderWidth);
console.log("a-bc=" + A.borderColor);
console.log("a-top=" + A.top);
console.log("a-left=" + A.left);
console.log("a-gpv=" + A.getPropertyValue("margin-bottom"));
console.log("a-gpv2=" + A.getPropertyValue("float"));
var B = getComputedStyle(document.getElementById("b"));
console.log("b-w=" + B.width);
console.log("b-h=" + B.height);
console.log("b-mt=" + B.marginTop);
console.log("b-mg=" + B.margin);
console.log("b-fl=" + B.cssFloat);
console.log("b-cl=" + B.clear);
console.log("b-pos=" + B.position);
console.log("b-top=" + B.top);
console.log("b-left=" + B.left);
console.log("b-right=" + B.right);
console.log("b-zi=" + B.zIndex);
console.log("b-vis=" + B.visibility);
console.log("b-disp=" + B.display);
console.log("b-lh=" + B.lineHeight);
console.log("b-op=" + B.opacity);
var C = getComputedStyle(document.getElementById("c"));
console.log("c-fs=" + C.fontSize);
console.log("c-lh=" + C.lineHeight);
console.log("c-w=" + C.width);
console.log("c-fw=" + C.fontWeight);
console.log("c-disp=" + C.display);
console.log("c-ta=" + C.textAlign);
var K = getComputedStyle(document.getElementById("kid"));
console.log("k-color=" + K.color);
console.log("k-ls=" + K.letterSpacing);
console.log("k-disp=" + K.display);
console.log("k-w=" + K.width);
var D = getComputedStyle(document.getElementById("d"));
console.log("d-disp=" + D.display);
console.log("d-w=" + D.width);
var E = getComputedStyle(document.getElementById("e"));
console.log("e-disp=" + E.display);
console.log("e-color=" + E.color);
console.log("e-bg=" + E.backgroundColor);
console.log("e-op=" + E.opacity);
console.log("e-ls=" + E.letterSpacing);
console.log("e-td=" + E.textDecorationLine);
console.log("e-lh=" + E.lineHeight);
console.log("e-mt=" + E.marginTop);
console.log("e-ff=" + (E.getPropertyValue("font-family") === "" ? "empty" : "bad"));
var ea = document.getElementById("a");
ea.style.marginTop = "33px";
console.log("w-mt=" + getComputedStyle(ea).marginTop);
console.log("w-mt-rd=" + ea.style.marginTop);
ea.style.width = "222px";
console.log("w-w=" + getComputedStyle(ea).width);
ea.style.opacity = "0.25";
console.log("w-op=" + getComputedStyle(ea).opacity);
ea.style.position = "absolute";
console.log("w-pos=" + getComputedStyle(ea).position);
ea.style.fontSize = "30px";
console.log("w-fs=" + getComputedStyle(ea).fontSize);
var eb = document.getElementById("b");
eb.style.zIndex = "9";
console.log("w-zi=" + getComputedStyle(eb).zIndex);
</script>
</body>
</html>
"""

DOMFORM_OK = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>已收到</title>
</head>
<body>
<h1>表单已收到</h1>
<p>收到：{q}</p>
</body>
</html>
"""

JSNET = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>动态页测试</title>
</head>
<body>
<h1>动态数据</h1>
<p id="out">等待数据</p>
<p id="xout">等待 XHR</p>
<p id="pout">等待 POST</p>
<p id="dout">等待错误</p>
<p id="sout">等待慢数据</p>
<p><button id="btn">计数</button> <span id="count">0</span></p>
<script>
var c = 0;
var cnt = document.getElementById("count");
document.getElementById("btn").addEventListener("click", function () { c++; cnt.textContent = "" + c; console.log("clicked=" + c); });
fetch("api.json").then(function (r) { return r.json(); }).then(function (d) {
    document.getElementById("out").textContent = "城市" + d.city + "温度" + d.temp;
    console.log("fetchjson name=" + d.name + " city=" + d.city + " temp=" + d.temp + " unit=" + d.unit);
});
var x = new XMLHttpRequest();
x.open("GET", "hello.txt");
x.onload = function () {
    document.getElementById("xout").textContent = "XHR:" + x.responseText;
    console.log("xhr status=" + x.status + " body=" + x.responseText);
};
x.send();
var x2 = new XMLHttpRequest();
x2.open("POST", "apiecho");
x2.onload = function () { console.log("xhrpost=" + x2.responseText); };
x2.send("x=9&y=zz");
fetch("apiecho", {method: "POST", body: "alpha=1&beta=two"}).then(function (r) { return r.text(); }).then(function (t) {
    document.getElementById("pout").textContent = "POST:" + t;
    console.log("post echo=" + t);
});
fetch("nope.json").then(function (r) {
    console.log("nf status=" + r.status + " ok=" + r.ok);
    return r.text();
}).then(function (t) { console.log("nf body len=" + t.length); });
fetch("https://127.0.0.1:9/dead").then(function (r) {
    console.log("dead unexpected ok");
}).catch(function (e) {
    console.log("dead caught");
    document.getElementById("dout").textContent = "网络错误";
});
fetch("slow.json").then(function (r) { return r.json(); }).then(function (d) {
    document.getElementById("sout").textContent = "慢数据" + d.slow;
    console.log("slow arrived=" + d.slow);
});
</script>
</body>
</html>
"""

# JSF-S2 mixed leg: an http page whose script fires two
# http fetches (/dapi.json, 300 ms server delay) and two
# https fetches (the tls-par fixture on :8450) at the
# same time; all four must settle with exact bodies.
JSMIX = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>JSF Mixed Page</title>
</head>
<body>
<h1>Mixed http and https fetches</h1>
<p id="h0">wait</p>
<p id="h1">wait</p>
<p id="s0">wait</p>
<p id="s1">wait</p>
<script>
var done = 0;
function fin() {
    done++;
    if (done == 4)
        console.log("jmix done");
}
function got(id, n, t) {
    document.getElementById(id).textContent = t;
    console.log("jmix " + n + "=" + t);
    fin();
}
fetch("dapi.json?a=1").then(function (r) { return r.text(); }).then(function (t) { got("h0", "h0", t); });
fetch("dapi.json?a=2").then(function (r) { return r.text(); }).then(function (t) { got("h1", "h1", t); });
fetch("https://127.0.0.1:8450/japi/0.json").then(function (r) { return r.text(); }).then(function (t) { got("s0", "s0", t); });
fetch("https://127.0.0.1:8450/japi/1.json").then(function (r) { return r.text(); }).then(function (t) { got("s1", "s1", t); });
</script>
</body>
</html>
"""

WS = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>WS Test</title>
</head>
<body>
<h1>WebSocket</h1>
<p id="st">connecting</p>
<script>
var ws = new WebSocket("ws://127.0.0.1:8131/ws");
ws.onopen = function () {
    console.log("ws open");
    document.getElementById("st").textContent = "open";
    ws.send("hello-ws-123");
};
ws.addEventListener("message", function (e) {
    console.log("ws lst " + e.data);
});
ws.onmessage = function (e) {
    console.log("ws msg " + e.data);
    if (e.data === "QklOAQI=") {
        ws.close();
    }
};
ws.onerror = function () { console.log("ws error"); };
ws.onclose = function (e) {
    console.log("ws close code=" + e.code);
    document.getElementById("st").textContent = "closed " + e.code;
};
var dead = new WebSocket("ws://127.0.0.1:9/ws");
dead.onerror = function () { console.log("ws dead error"); };
dead.onclose = function (e) {
    console.log("ws dead close code=" + e.code);
};
</script>
</body>
</html>
"""

WSS = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>WSS Test</title>
</head>
<body>
<h1>WebSocket Secure</h1>
<p id="st">connecting</p>
<script>
var ws = new WebSocket("wss://localhost:8132/ws");
ws.onopen = function () {
    console.log("wss open");
    document.getElementById("st").textContent = "open";
    ws.send("hello-wss-7");
};
ws.onmessage = function (e) {
    console.log("wss msg " + e.data);
    if (e.data === "hello-wss-7") {
        ws.close();
    }
};
ws.onerror = function () { console.log("wss error"); };
ws.onclose = function (e) {
    console.log("wss close code=" + e.code);
    document.getElementById("st").textContent = "closed " + e.code;
};
</script>
</body>
</html>
"""

# DNS-S4 pages: the WS-S1 dances, but against the NAMED
# host "localhost" for both schemes, so the WS engine's
# route decision (resolver first, proxy fallback) is
# what carries them. Locally the resolver is starved
# and the sockets must arrive via the fallback; on the
# spare host the same URLs resolve and connect direct.
WSDNS = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>WSDNS Test</title>
</head>
<body>
<h1>WebSocket Named</h1>
<p id="st">connecting</p>
<script>
var ws = new WebSocket("ws://localhost:8131/ws");
ws.onopen = function () {
    console.log("wsd open");
    document.getElementById("st").textContent = "open";
    ws.send("hello-wsd-123");
};
ws.onmessage = function (e) {
    console.log("wsd msg " + e.data);
    if (e.data === "QklOAQI=") {
        ws.close();
    }
};
ws.onerror = function () { console.log("wsd error"); };
ws.onclose = function (e) {
    console.log("wsd close code=" + e.code);
    document.getElementById("st").textContent = "closed " + e.code;
};
</script>
</body>
</html>
"""

WSSDNS = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>WSSDNS Test</title>
</head>
<body>
<h1>WebSocket Secure Named</h1>
<p id="st">connecting</p>
<script>
var ws = new WebSocket("wss://localhost:8132/ws");
ws.onopen = function () {
    console.log("wssd open");
    document.getElementById("st").textContent = "open";
    ws.send("hello-wssd-7");
};
ws.onmessage = function (e) {
    console.log("wssd msg " + e.data);
    if (e.data === "hello-wssd-7") {
        ws.close();
    }
};
ws.onerror = function () { console.log("wssd error"); };
ws.onclose = function (e) {
    console.log("wssd close code=" + e.code);
    document.getElementById("st").textContent = "closed " + e.code;
};
</script>
</body>
</html>
"""

API_JSON = '{"name":"alex","city":"无锡","temp":31,"unit":"C"}'
SLOW_JSON = '{"slow":"已到"}'
HELLO_TXT = "hello from xhr"

# FETCH-S1 fixture page: Headers (instance / array /
# object init, append-merge, forEach), a custom-method
# fetch with a Headers instance and a string body, a
# FormData fetch, an XHR with setRequestHeader, response
# header reads on both fetch and XHR, and an
# AbortController leg against /veryslow.json (6 s
# server delay, aborted at ~400 ms) followed by a
# normal fetch that must still complete. All markers
# are single-line console logs; the echo text comes
# from /hdecho with newlines folded to '|'.
JSFETCH = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Fetch API Test</title>
</head>
<body>
<h1>Fetch API</h1>
<p id="a">wait a</p>
<p id="b">wait b</p>
<p id="c">wait c</p>
<p id="d">wait d</p>
<script>
var h = new Headers();
h.append("X-One", "alpha");
h.append("X-One", "beta");
h.set("X-Two", "two");
console.log("hdr get=" + h.get("x-one") + " has=" + h.has("X-TWO") + " miss=" + h.get("nope"));
var ks = [];
h.forEach(function (v, k) { ks.push(k + "=" + v); });
console.log("hdr fe=" + ks.join(","));
var h2 = new Headers([["X-Arr", "arrval"]]);
var h3 = new Headers({"X-Obj": "objval"});
console.log("hdr arr=" + h2.get("x-arr") + " obj=" + h3.get("x-obj"));
fetch("hdecho", {method: "PUT", headers: h, body: "put-body-1"}).then(function (r) {
    console.log("f1 status=" + r.status + " rhdr=" + r.headers.get("x-reply") + " ct=" + r.headers.get("Content-Type"));
    return r.text();
}).then(function (t) {
    document.getElementById("a").textContent = t;
    console.log("f1 " + t.replace(/\\n/g, "|"));
});
var fd = new FormData();
fd.append("a", "1");
fd.append("b", "2");
fd.append("b", "3");
console.log("fd get=" + fd.get("b") + " all=" + fd.getAll("b").join(",") + " has=" + fd.has("a") + " miss=" + fd.get("zz"));
fetch("hdecho", {method: "POST", headers: {"X-Obj": "objval"}, body: fd}).then(function (r) {
    return r.text();
}).then(function (t) {
    document.getElementById("b").textContent = t;
    console.log("f2 " + t.replace(/\\n/g, "|"));
});
var x = new XMLHttpRequest();
x.open("POST", "hdecho");
x.setRequestHeader("X-Xhr", "yes");
x.setRequestHeader("X-Xhr", "more");
x.onload = function () {
    console.log("xhr rhdr=" + x.getResponseHeader("X-Reply") + " all=" + (x.getAllResponseHeaders().indexOf("hello-hdr") >= 0));
    document.getElementById("c").textContent = x.responseText;
    console.log("xhr " + x.responseText.replace(/\\n/g, "|"));
};
x.send("xb=1");
var ctl = new AbortController();
var t0 = Date.now();
fetch("veryslow.json", {signal: ctl.signal}).then(function (r) {
    console.log("abort unexpected resolve");
}).catch(function (e) {
    console.log("abort caught name=" + e.name + " fast=" + (Date.now() - t0 < 4000));
    document.getElementById("d").textContent = "aborted";
});
setTimeout(function () {
    ctl.abort();
    console.log("abort signaled aborted=" + ctl.signal.aborted);
}, 400);
setTimeout(function () {
    fetch("api.json").then(function (r) { return r.json(); }).then(function (d) {
        console.log("after abort fetch=" + d.name);
    });
}, 1200);
</script>
</body>
</html>
"""

# XHR-S1 fixture page: XHR abort() against
# /veryslow.json (6 s delay, aborted at ~400 ms;
# onabort must fire with readyState 4 inside the
# handler and readyState must read 0 afterwards,
# onerror must not fire), a follow-up request proving
# the engine slot really freed, an XHR timeout leg
# (timeout=800 against the same 6 s endpoint;
# ontimeout must fire, onload/onerror must not), a
# responseType "json" leg (response is the parsed
# object, responseText reads "", withCredentials
# accepted), a json parse-failure leg (response is
# null), and an unsupported responseType leg ("blob"
# behaves as text). All markers are single-line
# console logs.
JSXHR = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>XHR Test</title>
</head>
<body>
<h1>XHR</h1>
<p id="a">wait a</p>
<p id="b">wait b</p>
<p id="c">wait c</p>
<p id="d">wait d</p>
<script>
var j = new XMLHttpRequest();
j.open("GET", "api.json");
j.responseType = "json";
j.withCredentials = true;
j.onload = function () {
    console.log("xhr json name=" + j.response.name + " temp=" + j.response.temp + " textlen=" + j.responseText.length + " wc=" + j.withCredentials);
    document.getElementById("a").textContent = "json " + j.response.name;
};
j.send();
var jb = new XMLHttpRequest();
jb.open("GET", "hello.txt");
jb.responseType = "json";
jb.onload = function () {
    console.log("xhr jsonbad resp=" + (jb.response === null ? "null" : "obj"));
};
jb.send();
var b = new XMLHttpRequest();
b.open("GET", "hello.txt");
b.responseType = "blob";
b.onload = function () {
    console.log("xhr blob resp=" + b.response + " rt=" + b.responseType);
    document.getElementById("b").textContent = "blob " + b.response;
};
b.send();
var a = new XMLHttpRequest();
var aerr = "no";
a.open("GET", "veryslow.json");
a.onerror = function () { aerr = "yes"; };
a.onabort = function () {
    console.log("xhr abort fired rs=" + a.readyState);
    document.getElementById("c").textContent = "aborted";
    setTimeout(function () {
        console.log("xhr abort after rs=" + a.readyState + " err=" + aerr);
    }, 50);
};
a.send();
setTimeout(function () { a.abort(); }, 400);
setTimeout(function () {
    var f = new XMLHttpRequest();
    f.open("GET", "hello.txt");
    f.onload = function () {
        console.log("xhr after status=" + f.status + " body=" + f.responseText);
        document.getElementById("d").textContent = "after " + f.responseText;
    };
    f.send();
}, 1500);
setTimeout(function () {
    var t = new XMLHttpRequest();
    var t0 = Date.now();
    t.open("GET", "veryslow.json");
    t.timeout = 800;
    t.ontimeout = function () {
        console.log("xhr timeout fired dt=" + (Date.now() - t0));
    };
    t.onload = function () { console.log("xhr timeout bad load"); };
    t.onerror = function () { console.log("xhr timeout bad err"); };
    t.send();
}, 2200);
</script>
</body>
</html>
"""


def _big_png():
    """SAVEIMG-S1 oversize fixture: 280x200 RGB filled with
    deterministic per-pixel hash noise, so zlib cannot
    shrink it - the served size lands ~168 KB, above the
    guest's 128 KiB save cap and below its 256 KiB fetch
    cap. The guest must decode it fine yet refuse the
    save."""
    def chunk(typ, data):
        c = struct.pack(">I", len(data)) + typ + data
        return c + struct.pack(
            ">I", zlib.crc32(typ + data) & 0xFFFFFFFF)

    raw = bytearray()
    for y in range(200):
        raw.append(0)
        for x in range(280):
            v = (x * 374761393 + y * 668265263) & 0xFFFFFFFF
            v ^= v >> 13
            v = (v * 1274126177) & 0xFFFFFFFF
            v ^= v >> 16
            raw += bytes((v & 0xFF, (v >> 8) & 0xFF,
                          (v >> 16) & 0xFF))
    png = bytearray(b"\x89PNG\r\n\x1a\n")
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", 280, 200,
                                       8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    return bytes(png)


BIG_PNG = _big_png()

# DL-S1: download fixtures. The binary bodies are a
# deterministic arithmetic pattern (every byte value
# occurs, no structure an HTML parser could mistake for
# markup); the drive fetches the same endpoints with
# urllib and compares byte for byte against what the
# guest lands in its ATT region.
def _dl_bytes(n, seed):
    return bytes((((i * 37) ^ (i >> 3) ^ seed) & 0xFF)
                 for i in range(n))


DL_BIN = _dl_bytes(40000, 0x5A)     # under the 64 KiB cap
DL_BIG = _dl_bytes(100000, 0xA5)    # over the cap, under
                                    # the 256 KiB fetch cap
DL_REPORT = (b"Quarterly report download fixture.\n"
             b"Second line stays.\n")

# DL-S2 fixtures: Range-honouring big files for the
# chunked download engine. Sizes are chosen against
# the guest caps (fetch buffer 256 KiB, single-file
# cap 1.5 MiB) and the proxy relay cap (2 MiB):
# dl2big 1.25 MiB (over 1 MiB, under the cap),
# dl2huge 1.75 MiB (over the cap, relayed whole so
# the guest sees the true Content-Length),
# dl2cut/dl2norange/dl2slow 700000 B / 1.25 MiB.
DL2_BIG = _dl_bytes(1310720, 0x3C)
DL2_HUGE = _dl_bytes(1835008, 0xC3)
DL2_CUT = _dl_bytes(700000, 0x96)
DL2_NORANGE = _dl_bytes(700000, 0x69)
DL2_SLOW = _dl_bytes(1310720, 0xF0)
DL2_NAME_BODY = b"named-by-filename-star\n"
# dl2cut state: Range requests starting past 300000
# are cut with zero body bytes for the first three
# attempts - the proxy retries a short body three
# times, then surfaces an honest 502, so the guest
# keeps a partial record; the fourth attempt - the
# guest's resume - is served whole.
_dl2cut_attempts = [0]

DL_PAGE = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>DL Page</title>
</head>
<body>
<h1>Download fixtures</h1>
<p><a href="/dl.bin">binary file</a></p>
<p><a href="/report">report file</a></p>
<p><a href="/dlbig.bin">big file</a></p>
<p><a href="/page2.html">page two</a></p>
</body>
</html>
"""

CSS2A = """<!DOCTYPE html>
<html><head><title>布局甲</title><style>
#outer{margin:20px 30px;padding:10px 15px;border:4px solid #111111;background-color:#dddddd}
#inner{margin:12px 8px;padding:6px;border:2px solid #222222;background-color:#bbbbbb}
#w50{width:50%;margin-top:10px;padding:4px;border:2px solid #333333;background-color:#999999}
</style></head><body>
<div id="outer"><div id="inner">内层文字</div><div id="w50">半分</div></div>
</body></html>
"""

CSS2B = """<!DOCTYPE html>
<html><head><title>布局乙</title><style>
.fl{float:left}
.fr{float:right}
.cl{clear:both}
</style></head><body>
<p><img class="fl" src="demo.png" width="200" height="160">文字排版显示出来了文字排版显示出来了文字排版显示出来了文字排版显示出来了显示出来</p>
<p class="cl">清除段落</p>
<p><img class="fr" src="demo.png" width="150" height="90">文字排版显示出来了文字排版显示出来了文字排版显示出来了文字排版显示出来了</p>
</body></html>
"""

CSS2C = """<!DOCTYPE html>
<html><head><title>布局丙</title><style>
.ib{display:inline-block;width:180px;height:70px;padding:3px;border:2px solid #222222;background-color:#bbbbbb}
.ib2{display:inline-block;width:150px;height:70px;padding:3px;border:2px solid #222222;background-color:#dddddd}
#tall{height:90px;margin-top:10px;padding:4px;border:2px solid #333333;background-color:#999999}
</style></head><body>
<p><span class="ib">块一</span><span class="ib2">块二</span>同行文字</p>
<div id="tall"></div>
</body></html>
"""
MGN1 = """<!DOCTYPE html>
<html><head><title>MGN1</title><style>
.a1{margin-bottom:30px;background-color:#c00000}
.b1{margin-top:20px;background-color:#00c000}
.a2{margin-bottom:-10px;background-color:#c00000}
.b2{margin-top:-24px;background-color:#00c000}
.a3{margin-bottom:30px;background-color:#c00000}
.b3{margin-top:-12px;background-color:#00c000}
</style></head><body>
<div class="a1">内层文字</div><div class="b1">内层文字</div><div class="a2">内层文字</div><div class="b2">内层文字</div><div class="a3">内层文字</div><div class="b3">内层文字</div>
</body></html>
"""

MGN2 = """<!DOCTYPE html>
<html><head><title>MGN2</title><style>
.s{background-color:#888888}
.p1{margin-top:10px;background-color:#aaaaaa}
.c1{margin-top:40px;background-color:#bbbbbb}
.p2{margin-top:10px;border:3px solid #333333;background-color:#aaaaaa}
.c2{margin-top:40px;background-color:#bbbbbb}
.p3{margin-top:-10px;background-color:#aaaaaa}
.c3{margin-top:30px;background-color:#bbbbbb}
</style></head><body>
<div class="s">内层文字</div><div class="p1"><div class="c1">内层文字</div></div><div class="p2"><div class="c2">内层文字</div></div><div class="p3"><div class="c3">内层文字</div></div>
</body></html>
"""

MGN3 = """<!DOCTYPE html>
<html><head><title>MGN3</title><style>
.pp{margin-bottom:10px;background-color:#aaaaaa}
.cc{margin-bottom:44px;background-color:#bbbbbb}
.bb{margin-top:6px;background-color:#00c000}
.e{margin-top:26px;margin-bottom:14px}
.b2{margin-top:10px;background-color:#00c000}
</style></head><body>
<div class="pp"><div class="cc">内层文字</div></div><div class="bb">内层文字</div><div class="e"></div><div class="b2">内层文字</div>
</body></html>
"""

MGN4 = """<!DOCTYPE html>
<html><head><title>MGN4</title><style>
.s{background-color:#888888}
.fl2{float:left;width:200px;margin-bottom:30px;background-color:#c00000}
.nb{margin-top:20px;background-color:#00c000}
.s2{margin-bottom:22px;background-color:#888888}
.ab{position:absolute;margin-top:25px;background-color:#c00000}
.b3{margin-top:15px;background-color:#00c000}
</style></head><body>
<div class="s">内层文字</div><div class="fl2">半分</div><div class="nb">内层文字</div><div class="s2">内层文字</div><div class="ab">半分</div><div class="b3">内层文字</div>
</body></html>
"""

CSS3A = """<!DOCTYPE html>
<html><head><title>外部表页</title>
<link rel="stylesheet" href="css3a.css">
</head><body>
<div class="panel">外部表定版式</div>
</body></html>
"""

CSS3A_CSS = """@import url("never-fetched.css");
.panel { margin-top: 24px; margin-left: 40px; margin-right: 40px; padding: 12px; border: 4px solid #123456; background-color: #fedcba; color: #101010; }
@media screen { .panel { color: #204060; } }
@media print { .panel { color: #ff0000; background-color: #00ff00; } }
"""

CSS3B = """<!DOCTYPE html>
<html><head><title>样式序页</title>
<link rel="stylesheet" href="css3b.css">
<style>
.c1 { color: #1111ee; }
.c2 { color: #11ee11; }
#win { color: #ee1111; }
</style>
<link rel="stylesheet" href="css3b2.css">
</head><body>
<p class="c1">甲段文字</p>
<p class="c2">乙段文字</p>
<p id="win" style="color:#ee11ee">三段文字</p>
</body></html>
"""

CSS3B_CSS = """.c1 { color: #ee1111; }
"""

CSS3B2_CSS = """.c2 { color: #ee8811; }
"""

# IMPORT-S1 fixtures: @import following.
# imp1: a <link> sheet whose leading @import pulls in a
# second sheet; the imported sheet's .imark background
# must land, and on the shared .iown selector the
# importer's own rule (later in cascade order) must win
# over the imported one.
IMP1 = """<!DOCTYPE html>
<html><head><title>导入甲页</title>
<link rel="stylesheet" href="imp1.css">
</head><body>
<div class="imark">导入标记</div>
<p class="iown">导入者胜</p>
</body></html>
"""

IMP1_CSS = """@import url("imp1b.css");
.iown { color: #112211; }
"""

IMP1B_CSS = """.imark { background-color: #00bb00; padding: 20px; }
.iown { color: #bb0000; }
"""

# imp2: a <style> block @import (string form) into a
# subdirectory; that sheet imports a sibling by bare name
# (per-sheet base resolution), two chain levels deep; the
# nearer sheet wins the shared .a2 selector.
IMP2 = """<!DOCTYPE html>
<html><head><title>导入乙页</title><style>
@import "imp/imp2a.css";
.own2 { color: #222222; }
</style></head><body>
<div class="b2">链深二</div>
<p class="a2">近者胜</p>
<p class="own2">本页规则</p>
</body></html>
"""

IMP2A_CSS = """@import url("imp2b.css");
.a2 { color: #0000cc; }
"""

IMP2B_CSS = """.b2 { background-color: #cc7700; padding: 12px; }
.a2 { color: #cc0000; }
"""

# imp3: an import cycle (a imports b, b imports a). The
# page must load, both sheets' own rules must land, and
# the cyclic re-entry must be skipped, not recursed.
IMP3 = """<!DOCTYPE html>
<html><head><title>导入环页</title>
<link rel="stylesheet" href="imp3a.css">
</head><body>
<div class="c3b">环乙标记</div>
<p class="c3">环甲文字</p>
</body></html>
"""

IMP3A_CSS = """@import "imp3b.css";
.c3 { color: #123123; }
"""

IMP3B_CSS = """@import "imp3a.css";
.c3b { background-color: #321321; padding: 12px; }
"""

# imp4: an @import after a rule is invalid and must be
# ignored - imp4b.css is never requested (the site log
# proves it) and its red background never lands.
IMP4 = """<!DOCTYPE html>
<html><head><title>导入后页</title><style>
.t4 { color: #101010; }
@import "imp4b.css";
</style></head><body>
<p class="t4">晚到导入</p>
<div class="t4b">不应红</div>
</body></html>
"""

IMP4B_CSS = """.t4b { background-color: #ff0000; padding: 12px; }
"""

# imp5: media-carrying @imports - the print one registers
# as skipped and is never fetched (its red must not
# land); the screen one (with a real feature condition)
# is fetched and applies.
IMP5 = """<!DOCTYPE html>
<html><head><title>导入条件页</title><style>
@import "imp5p.css" print;
@import "imp5s.css" screen and (min-width: 100px);
</style></head><body>
<p class="m5">条件导入</p>
</body></html>
"""

IMP5P_CSS = """.m5 { color: #ff0000; }
"""

IMP5S_CSS = """.m5 { color: #00aa00; }
"""

CSS4A = """<!DOCTYPE html>
<html><head><title>选择器甲</title><style>
#a1 p { color: #d11111; }
#a1 > p { background-color: #1111d1; }
p + p { color: #11d111; }
.x1 .x2 .x3 { color: #d1d111; }
div section p { color: #11d1d1; }
</style></head><body>
<div id="a1">
<p>甲一</p>
<p>甲二</p>
<div><p>甲三</p></div>
</div>
<p>甲四</p>
<div class="x1"><div class="x2"><p class="x3">甲五</p></div></div>
<div><section><p>甲六</p></section></div>
<div id="a2"><p>甲七</p><p>甲八</p></div>
</body></html>
"""

CSS4B = """<!DOCTYPE html>
<html><head><title>选择器乙</title><style>
[data-k] { color: #aa1111; }
[data-k="v2"] { color: #11aa11; }
[href^="https"] { color: #1111aa; }
[href$=".pdf"] { color: #aa11aa; }
[data-u*="mid"] { background-color: #aaaa11; }
li:first-child { color: #11aaaa; }
li:last-child { background-color: #aa5511; }
li:nth-child(even) { color: #555555; }
li:nth-child(2) { color: #aa1111; }
li:nth-child(odd) { font-weight: bold; }
#nb p:not(.skip) { color: #cc6611; }
</style></head><body>
<p data-k="v1">乙一</p>
<p data-k="v2">乙二</p>
<p><a href="https://example.com/x">乙三</a></p>
<p><a href="http://example.com/f.pdf">乙四</a></p>
<p data-u="xxmidxx">乙五</p>
<ul>
<li>项一</li>
<li>项二</li>
<li>项三</li>
<li>项四</li>
</ul>
<div id="nb"><p class="skip">乙六</p>
<p>乙七</p></div>
</body></html>
"""

CSS4C = """<!DOCTYPE html>
<html><head><title>选择器丙</title></head><body>
<div id="w1">
<p class="m">丙一</p>
<p>丙二</p>
<section><p class="m">丙三</p></section>
</div>
<ul id="w2">
<li>丁一</li>
<li>丁二</li>
<li>丁三</li>
</ul>
<script>
var q = function(s){ return document.querySelectorAll(s).length; };
console.log("c-desc=" + q("#w1 p"));
console.log("c-child=" + q("#w1 > p"));
console.log("c-adj=" + q("p + p"));
console.log("c-attr=" + q("[class]"));
console.log("c-attreq=" + q('[class="m"]'));
console.log("c-first=" + q("li:first-child"));
console.log("c-last=" + q("li:last-child"));
console.log("c-nth=" + q("li:nth-child(2)"));
console.log("c-odd=" + q("li:nth-child(odd)"));
console.log("c-not=" + q("p:not(.m)"));
console.log("c-one=" + (document.querySelector("#w1 .m").textContent === "丙一"));
console.log("c-chain=" + q("#w1 section p"));
console.log("c-el=" + document.getElementById("w1").querySelectorAll("p").length);
console.log("c-bad=" + q("p:hover"));
console.log("c-list=" + q("p, li"));
</script>
</body></html>
"""

CSS5A = """<!DOCTYPE html>
<html><head><title>字号页</title><style>
.half { font-size: 50%; }
.dbl { font-size: 2em; }
.qtr { font-size: 0.5em; }
.pt { font-size: 12pt; }
.rem { font-size: 1.5rem; }
.px72 { font-size: 72px; }
.pct200 { font-size: 200%; }
</style></head><body>
<div style="font-size:40px">
<p id="pa">基准四十</p>
<p class="half" id="pb">半分之五</p>
<p class="dbl" id="pc">相对大小</p>
<div class="dbl"><p class="qtr" id="pd">内层半分</p></div>
</div>
<p class="pt" id="pe">点制十六</p>
<p class="rem" id="pf">根一五号</p>
<p class="px72" id="pg">七二像素</p>
<p class="pct200" id="ph">百分二百</p>
<script>
var q = function(id){ return getComputedStyle(document.getElementById(id)).fontSize; };
console.log("fa=" + q("pa"));
console.log("fb=" + q("pb"));
console.log("fc=" + q("pc"));
console.log("fd=" + q("pd"));
console.log("fe=" + q("pe"));
console.log("ff=" + q("pf"));
console.log("fg=" + q("pg"));
console.log("fh=" + q("ph"));
</script>
</body></html>
"""

CSS5B = """<!DOCTYPE html>
<html><head><title>淡显页</title><style>
.halfbg { background-color: #c81e1e; opacity: 0.5; }
.halftx { color: #22c55e; opacity: 0.5; }
</style></head><body>
<p class="halfbg">半淡背景</p>
<p class="halftx">半淡文字</p>
<div style="opacity:0.5"><p style="opacity:0.5; background-color:#1111cc; color:#ffffff">内外乘积</p></div>
<p style="opacity:0">全淡不见</p>
<p><img src="demo.png" width="120" height="80" style="opacity:0.5"></p>
</body></html>
"""

CSS5C = """<!DOCTYPE html>
<html><head><title>划线页</title><style>
.u { color: #eab308; text-decoration: underline; }
.s { color: #eab308; text-decoration: line-through; }
.b2 { color: #eab308; text-decoration: underline line-through; }
.hid { visibility: hidden; }
.ls { letter-spacing: 6px; }
</style></head><body>
<p class="u">下划线段</p>
<p class="s">删除线段</p>
<p class="b2">双线段落</p>
<p class="hid">隐形段落</p>
<p class="hid">隐形<span style="visibility:visible">现形</span>段落</p>
<p>可见收尾</p>
<p class="ls">字距排排</p>
<p>字距排排</p>
</body></html>
"""

CSS5D = """<!DOCTYPE html>
<html><head><title>复刻页</title><style>
p + p { font-size: .875em; opacity: .6; }
</style></head><body>
<p>First para text</p>
<p>Second para text</p>
<script>
var ps = document.querySelectorAll("p");
console.log("pp1=" + getComputedStyle(ps[0]).fontSize);
console.log("pp2=" + getComputedStyle(ps[1]).fontSize);
</script>
</body></html>
"""

CSS6A = """<!DOCTYPE html>
<html><head><title>定位甲页</title><style>
#r1 { position: relative; left: 40px; top: 30px; width: 200px; height: 60px; background-color: #112233; }
#sib { width: 200px; height: 60px; background-color: #445566; }
#r2 { position: relative; right: 20px; bottom: 10px; width: 100px; height: 40px; background-color: #778899; }
</style></head><body>
<div id="r1">甲一相对</div>
<div id="sib">甲二兄弟</div>
<div id="r2">甲三</div>
</body></html>
"""

CSS6B = """<!DOCTYPE html>
<html><head><title>定位乙页</title></head><body>
<div id="anc" style="position:relative; width:600px; height:300px; margin:20px; padding:10px; border:4px solid #101010; background-color:#202020">
<div id="ab" style="position:absolute; left:50px; top:40px; width:120px; height:80px; background-color:#aa0000">乙一</div>
<div id="ab2" style="position:absolute; right:30px; bottom:20px; width:100px; height:50px; background-color:#00aa00">乙二</div>
</div>
<div id="after" style="height:40px; background-color:#0000aa">乙三后续</div>
<div id="free" style="position:absolute; left:10px; top:200px; width:80px; height:80px; background-color:#aa5500">乙四</div>
</body></html>
"""

CSS6C = """<!DOCTYPE html>
<html><head><title>定位丙页</title></head><body>
<div id="fx" style="position:fixed; right:20px; top:10px; width:150px; height:70px; background-color:#aa00aa">丙一</div>
<div style="background-color:#005500; height:60px">丙二流块</div>
""" + "".join(f"<p>丙段{i:02d}填充文字行</p>\n" for i in range(40)) + """</body></html>
"""

CSS6D = """<!DOCTYPE html>
<html><head><title>定位丁页</title></head><body>
<div id="z1" style="position:absolute; left:0px; top:100px; width:200px; height:120px; background-color:#aa0000; z-index:1">丁一层一</div>
<div id="z2" style="position:absolute; left:60px; top:130px; width:100px; height:60px; background-color:#00aa00; z-index:3">丁二</div>
<div id="z3" style="position:absolute; left:120px; top:160px; width:200px; height:120px; background-color:#0000aa; z-index:2">丁三层二</div>
<div id="negp" style="width:400px; height:200px; background-color:#666666">
<div id="neg" style="position:absolute; left:20px; top:250px; width:200px; height:100px; background-color:#aaaa00; z-index:-1">丁四负层</div>
</div>
<div id="flow" style="background-color:#006666">丁五流内</div>
</body></html>
"""

CSS7A = """<!DOCTYPE html>
<html><head><title>弹性甲页</title><style>
#grow { display: flex; width: 900px; }
#grow div { flex: 1; height: 50px; }
#g1 { background-color: #aa0000; }
#g2 { background-color: #00aa00; }
#g3 { background-color: #0000aa; }
#between { display: flex; width: 900px; justify-content: space-between; }
#between div { width: 100px; height: 40px; background-color: #aa5500; }
#rev { display: flex; flex-direction: row-reverse; width: 600px; }
#rev div { width: 100px; height: 40px; background-color: #005555; }
</style></head><body>
<div id="grow"><div id="g1">甲一</div><div id="g2">甲二</div><div id="g3">甲三</div></div>
<div id="between"><div>甲四</div><div>甲五</div><div>甲六</div></div>
<div id="rev"><div>甲七</div><div>甲八</div><div>甲九</div></div>
</body></html>
"""

CSS7B = """<!DOCTYPE html>
<html><head><title>弹性乙页</title><style>
#wrap { display: flex; flex-wrap: wrap; gap: 10px; width: 500px; align-items: center; }
#wrap div { width: 200px; background-color: #336699; }
#w1 { height: 40px; }
#w2 { height: 60px; }
#w3 { height: 40px; }
#w4 { height: 40px; }
#ac { display: flex; flex-wrap: wrap; gap: 10px; width: 500px; height: 200px; align-content: center; }
#ac div { width: 200px; height: 40px; background-color: #996633; }
</style></head><body>
<div id="wrap"><div id="w1">乙一</div><div id="w2">乙二</div><div id="w3">乙三</div><div id="w4">乙四</div></div>
<div id="ac"><div>乙五</div><div>乙六</div><div>乙七</div></div>
</body></html>
"""

CSS7C = """<!DOCTYPE html>
<html><head><title>弹性三页</title><style>
#col { display: flex; flex-direction: column; width: 400px; height: 300px; align-items: center; }
#col div { width: 100px; flex: 1; background-color: #663399; }
#c2 { align-self: flex-end; }
#ord { display: flex; width: 600px; }
#ord div { width: 100px; height: 40px; background-color: #339966; }
#o1 { order: 2; }
#o2 { order: 1; }
#o3 { order: 3; }
</style></head><body>
<div id="col"><div id="c1">三一</div><div id="c2">三二</div></div>
<div id="ord"><div id="o1">三三</div><div id="o2">三四</div><div id="o3">三五</div></div>
</body></html>
"""

CSS7D = """<!DOCTYPE html>
<html><head><title>弹性四页</title><style>
#shr { display: flex; width: 600px; }
#shr div { flex: 0 1 300px; height: 40px; background-color: #996699; }
#self { display: flex; width: 600px; height: 120px; }
#s1 { width: 100px; height: 40px; align-self: flex-end; background-color: #aa0000; }
#s2 { width: 100px; height: 40px; align-self: center; background-color: #00aa00; }
#s3 { width: 100px; background-color: #0000aa; }
#outer { display: flex; width: 600px; }
#inner { display: flex; width: 300px; height: 60px; }
#inner div { flex: 1; height: 60px; background-color: #cc6600; }
#side { width: 100px; height: 60px; background-color: #006666; }
#anon { display: flex; width: 400px; }
#anon div { width: 100px; height: 40px; background-color: #666600; }
</style></head><body>
<div id="shr"><div>四一</div><div>四二</div><div>四三</div></div>
<div id="self"><div id="s1">四四</div><div id="s2">四五</div><div id="s3">四六</div></div>
<div id="outer"><div id="inner"><div>四七</div><div>四八</div></div><div id="side">四九</div></div>
<div id="anon">甲乙<div>四十</div></div>
</body></html>
"""

TBL1 = """<!DOCTYPE html>
<html><head><title>表格甲页</title>
<style>
table { border-collapse: collapse; }
th { border: 2px solid #334155; padding: 6px 10px; background-color: #dddddd; }
td { border: 2px solid #334155; padding: 6px 10px; }
.hot { background-color: #ffe08a; }
</style>
</head><body>
<table>
<caption>数据表</caption>
<tr><th>Name</th><th>Qty</th><th>Price</th></tr>
<tr><td>apple</td><td>12</td><td>3.5</td></tr>
<tr><td class="hot">banana</td><td><a href="page2.html">34</a></td><td>2.75</td></tr>
</table>
</body></html>
"""

TBL2 = """<!DOCTYPE html>
<html><head><title>表格乙页</title>
<style>
table { border-collapse: collapse; }
td { border: 2px solid #334155; padding: 6px 10px; }
</style>
</head><body>
<table>
<tr><td colspan="2">WideCell</td><td>C</td></tr>
<tr><td rowspan="2">TallCell</td><td>E</td><td>F</td></tr>
<tr><td>H</td><td>I</td></tr>
</table>
</body></html>
"""

TBL3 = """<!DOCTYPE html>
<html><head><title>表格三页</title>
<style>
td { border: 2px solid #334155; padding: 6px 10px; }
.wide { width: 200px; }
</style>
</head><body>
<table>
<tr><td class="wide">aaaa bbbb cccc dddd eeee ffff gggg hhhh iiii jjjj</td><td>Top</td></tr>
<tr><td>Short</td><td>End</td></tr>
</table>
</body></html>
"""

# ---- GIFANIM-S1: hand-built multi-frame fixtures ----
# Same LZW packing discipline as the GIF-S1 host corpus.


def _anim_lzw(indices, min_code):
    clear = 1 << min_code
    eoi = clear + 1
    codes = []
    width = min_code + 1
    nxt = eoi + 1
    d = {}

    def emit(c):
        codes.append((c, width))

    emit(clear)
    if indices:
        w = (indices[0],)
        for k in indices[1:]:
            wk = w + (k,)
            if wk in d:
                w = wk
            else:
                emit(w[0] if len(w) == 1 else d[w])
                d[wk] = nxt
                nxt += 1
                if nxt - 1 == (1 << width) and width < 12:
                    width += 1
                w = (k,)
        emit(w[0] if len(w) == 1 else d[w])
    emit(eoi)
    acc = 0
    nbits = 0
    out = bytearray()
    for c, wd in codes:
        acc |= c << nbits
        nbits += wd
        while nbits >= 8:
            out.append(acc & 0xFF)
            acc >>= 8
            nbits -= 8
    if nbits:
        out.append(acc & 0xFF)
    return bytes(out)


def _anim_subblocks(data):
    out = bytearray()
    for i in range(0, len(data), 255):
        chunk = data[i:i + 255]
        out.append(len(chunk))
        out += chunk
    out.append(0)
    return bytes(out)


def _anim_gif(w, h, palette, frames, loop=None, bg=0):
    """frames: (left, top, fw, fh, indices, delay_cs,
    disposal, trans_index_or_None)"""
    n = 1
    while (1 << n) < len(palette):
        n += 1
    size = max(n, 2)
    out = bytearray(b"GIF89a")
    out += struct.pack("<HH", w, h)
    out += bytes([0x80 | ((size - 1) << 4) | (size - 1),
                  bg, 0])
    for i in range(1 << size):
        out += bytes(palette[i]) if i < len(palette) \
            else b"\x00\x00\x00"
    if loop is not None:
        out += b"\x21\xff\x0bNETSCAPE2.0\x03\x01"
        out += struct.pack("<H", loop) + b"\x00"
    for (left, top, fw, fh, idx, delay, disp,
         trans) in frames:
        g = bytearray(b"\x21\xf9\x04\x00\x00\x00\x00\x00")
        g[3] = ((disp & 7) << 2) | (1 if trans is not None
                                    else 0)
        g[4] = delay & 0xFF
        g[5] = (delay >> 8) & 0xFF
        g[6] = trans if trans is not None else 0
        out += bytes(g)
        out.append(0x2C)
        out += struct.pack("<HHHH", left, top, fw, fh)
        out.append(0)
        mc = max(2, size)
        out.append(mc)
        out += _anim_subblocks(_anim_lzw(idx, mc))
    out.append(0x3B)
    return bytes(out)


_ANIM_DIGITS = {
    1: ("010", "110", "010", "010", "111"),
    2: ("111", "001", "111", "100", "111"),
    3: ("111", "001", "111", "001", "111"),
    4: ("101", "101", "111", "001", "001"),
}


def _anim_frame(color, digit):
    px = [color] * (120 * 80)
    pat = _ANIM_DIGITS[digit]
    for r in range(5):
        for c in range(3):
            if pat[r][c] == "1":
                for dy in range(4):
                    for dx in range(4):
                        px[(8 + 4 * r + dy) * 120 +
                           8 + 4 * c + dx] = 0
    return px


# palette: 0 white, 1 red, 2 green, 3 blue, 4 yellow
_ANIM_PAL = [(255, 255, 255), (255, 59, 48),
             (52, 199, 89), (10, 132, 255),
             (255, 204, 0)]
ANIM_GIF = _anim_gif(
    120, 80, _ANIM_PAL,
    [(0, 0, 120, 80, _anim_frame(1, 1), 100, 1, None),
     (0, 0, 120, 80, _anim_frame(2, 2), 100, 1, None),
     (0, 0, 120, 80, _anim_frame(3, 3), 100, 1, None),
     (0, 0, 120, 80, _anim_frame(4, 4), 100, 1, None)],
    loop=0)

# ANIM-S1 fixture images (120x80, 4 frames, 1 s each,
# loop forever, digit frames like the GIF anim fixture),
# produced by tools/gen-anim-tests.py and embedded as
# base64; bytes are served verbatim. anim.png is an
# APNG (default image = frame 0), anim.webp a lossless
# animated WebP with the same visuals.
ANIM_PNG = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAHgAAABQCAYAAADSm7GJAAAACGFjVEwAAAAEAAAAAHzN"
    "ZtAAAAAaZmNUTAAAAAAAAAB4AAAAUAAAAAAAAAAAAAEAAQAAx8XcAAAAAQNJREFUeJzt"
    "2TEKg0AQQNEYciB7z58+NzJ1bESiJPt5r7MQFj7D4Dqty7zeyLr/+gBcS+A4geMEjhM4"
    "TuA4geMeR1+Ynq+P53WZTzoKVzDBcQLHCRy3u4O3O5exmOA4geMEjtvdwdvvXDt5LCY4"
    "TuA4geMEjhM4TuA4geO+vov2f/i/meA4geMEjjt8F81YTHCcwHECxwkcJ3CcwHECxwkc"
    "J3CcwHECxwkcJ3CcwHECxwkcJ3CcwHECxwkcJ3CcwHECxwkcJ3CcwHECxwkcJ3CcwHEC"
    "xwkcJ3CcwHECxwkcJ3CcwHECxwkcJ3CcwHECxwkcJ3CcwHECxwkcJ3CcwHECx70BHLIQ"
    "qeSE0wsAAAAaZmNUTAAAAAEAAAB4AAAAUAAAAAAAAAAAAAEAAQAAXLY21AAAAIpmZEFU"
    "AAAAAnic7dnBDYJAEEBRNZbExVKo0FK42JPevWxQVPx570zIJj+TycJxWub7gazTrw/A"
    "ZwkcJ3CcwHECxwkcJ3DcefTA7XJd9cJpmV8+DNszwXECxwkcN9zBo526dkfzXSY4TuA4"
    "geM2vwezLyY4TuA4geOGO/iZb83/xQTHCRwncNzqHTy6F9vRtkL5KgAAAIpmZEFUAAAA"
    "A/tiguMEjhM47u3/weybCY4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHj"
    "BI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7g"
    "OIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7guAd4IRBTryjPdwAAABpmY1RMAAAABAAA"
    "AHgAAABQAAAAAAAAAAAAAQABAADHmX2TAAAAgWZkQVQAAAAFeJzt10EKg0AQAMEYPPnm"
    "HH1zrvqERZKYpak6iyw0wzDLth/Hg6znvx/AbwkcJ3CcwHECxwkcJ3DcOvrg/Vou/XDb"
    "ndUzMcFxAscJHDfcwaOdenVHcy8THCdwnMBxX7+DmYsJjhM4TuA4d3CcCY4TOE7gOHdw"
    "nAmOEzhO4LjfLFrRAAAAgWZkQVQAAAAGj+9g5maC4wSOEzhO4DiB4wSOEzhO4DiB4wSO"
    "EzhO4DiB4wSOEzhO4DiB4wSOEzhO4DiB4wSOEzhO4DiB4wSOEzhO4DiB4wSOEzhO4DiB"
    "4wSOEzhO4DiB4wSOEzhO4DiB4wSOEzhO4DiB4wSOEzhO4DiB4wSOEzjuBHXxEKvosceb"
    "AAAAGmZjVEwAAAAHAAAAeAAAAFAAAAAAAAAAAAABAAEAALF8RK4AAACDZmRBVAAAAAh4"
    "nO3asQnDMBRAQTtkpOw/gXdS6qgRLoLF464zVmF4fISEz3Ed4yDr9fQH8F8CxwkcJ3Cc"
    "wHECxwkc914tOD+/z+O6955nmeA4geMEjhM4TuA4geMEjlueg2fzuZe9meA4geMEjlvu"
    "wau7ZXvy3kxwnMBxAscJHCdwnMBxAsfdkpFgoAAAAINmZEFUAAAACb6LnvkHa28mOE7g"
    "OIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4T"
    "OE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHjBI4TOE7gOIHj"
    "BI4TOE7gOIHjvp4uC3KQb4JMAAAAAElFTkSuQmCC")

ANIM_WEBP = base64.b64decode(
    "UklGRiIEAABXRUJQVlA4WAoAAAASAAAAdwAATwAAQU5JTQYAAAAAAAAAAABBTk1GqgAA"
    "AAAAAAAAAHcAAE8AAOgDAAJWUDhMkgAAAC93wBMADzA78z8w8x94MNNGCg7w7xIH3R/Y"
    "I/qvIG0Dpg52RQAAAAAAAAAAAAAAAAAAAOhVKsyu3lNezSYAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAA/L0rQU5NRhQBAAAAAAAAAAB3AABPAADoAwAAVlA4TPsAAAAv"
    "d8ATEBcwx0MzWfMfgAdFbRtJJTkkzXRm9vhG9F9t2zaMVm8l5QYAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAqdTJN+Wie5PO9GSS5FAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA+PCXAwBBTk1G"
    "EAEAAAAAAAAAAHcAAE8AAOgDAABWUDhM+AAAAC93wBMQFzCEozD/8x+AB0VtG0klOSTN"
    "dGb2+Eb0n2jaJnauajcAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACQ5GTN+WiP"
    "6lwne1RnAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAA+/HIAQU5NRhABAAAAAAAAAAB3AABPAADoAwAAVlA4TPcA"
    "AAAvd8ATEBcwzPMf8x/goKhtI6kkh6SZzswe34j+q23bhtHsrSU3AAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAELmUOpmuJEfTdPi/AAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAADw4S8HAA==")

ANIM2 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>动图相册测试页</title>
</head>
<body>
<h1>动图相册测试</h1>
<p>点图片选中，再点存图保存到相册。</p>
<img src="anim.png" alt="动图">
<img src="anim.webp" alt="动图">
<p>动图相册测试结束。</p>
</body>
</html>
"""

ANIM_HTML = """<!DOCTYPE html>
<html><head><title>GIF Anim</title></head>
<body>
<p>GIF ANIM TEST</p>
<img src="/anim.gif" alt="animpic">
<p>END OF PAGE</p>
</body></html>
"""


def _disp_rect(px, x, y, w, h, color):
    for yy in range(y, y + h):
        for xx in range(x, x + w):
            px[yy * 120 + xx] = color


# disposal showcase - true sub-rectangle frames, so
# untouched canvas really persists: F0 full red keep;
# F1 green rect, disposal 2 (its rect restores to the
# background colour, white); F2 blue rect keep; F3
# yellow rect, disposal 3 (restores the pre-F3
# canvas); F4 green rect bottom-right keep.
_d0 = [1] * (120 * 80)
_d1 = [2] * (30 * 20)
_d2 = [3] * (30 * 20)
_d3 = [4] * (30 * 20)
_d4 = [2] * (30 * 20)
DISP_GIF = _anim_gif(
    120, 80, _ANIM_PAL,
    [(0, 0, 120, 80, _d0, 100, 1, None),
     (45, 30, 30, 20, _d1, 100, 2, None),
     (0, 0, 30, 20, _d2, 100, 1, None),
     (45, 30, 30, 20, _d3, 100, 3, None),
     (90, 60, 30, 20, _d4, 100, 1, None)],
    loop=0)

DISP_HTML = """<!DOCTYPE html>
<html><head><title>GIF Disp</title></head>
<body>
<p>GIF DISP TEST</p>
<img src="/disp.gif" alt="disppic">
<p>END OF PAGE</p>
</body></html>
"""

# ---- GIF-S2: gallery animation fixtures ----
# oneframe.gif: a single-frame GIF (blue field, digit
# 3) - the gallery must show it statically, no anim
# state. biganim.gif: 800x600 x 3 frames = 1,440,000
# pixels, beyond the gallery frame budget (gal_px =
# 1024*1024 across all frames), so the gallery must
# fall back to the static first frame (red) with a
# capped marker; the file itself is tiny (solid frames
# LZW-crush) and well under the 128 KiB save cap.
ONEFRAME_GIF = _anim_gif(
    120, 80, _ANIM_PAL,
    [(0, 0, 120, 80, _anim_frame(3, 3), 100, 1, None)],
    loop=None)

BIGANIM_GIF = _anim_gif(
    800, 600, _ANIM_PAL,
    [(0, 0, 800, 600, [1] * (800 * 600), 100, 1, None),
     (0, 0, 800, 600, [2] * (800 * 600), 100, 1, None),
     (0, 0, 800, 600, [3] * (800 * 600), 100, 1, None)],
    loop=0)

GIFGAL = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>GIF 相册测试页</title>
</head>
<body>
<h1>GIF 相册测试</h1>
<p>点图片选中，再点存图保存到相册。</p>
<img src="anim.gif" alt="动图">
<img src="oneframe.gif" alt="静态图">
<img src="biganim.gif" alt="大动图">
<p>GIF 相册测试结束。</p>
</body>
</html>
"""

CSS8 = """<!DOCTYPE html>
<html><head><title>Media MQ</title>
<style>
.mq { background-color: #202020; color: #eeeeee; }
@media (max-width: 1200px) { .t1 { background-color: #aa0000; } }
@media (max-width: 900px) { .t2 { background-color: #00aa00; } }
@media (min-width: 900px) { .t3 { background-color: #0000aa; } }
@media (min-width: 1200px) { .t4 { background-color: #aaaa00; } }
@media (orientation: portrait) { .t5 { background-color: #aa00aa; } }
@media (orientation: landscape) { .t5 { background-color: #00aaaa; } }
@media screen and (min-width: 700px) and (max-width: 1100px) { .t6 { background-color: #aa5500; } }
@media not screen and (min-width: 700px) { .t6 { background-color: #0055aa; } }
@media (min-width: 600px) {
@media (max-width: 900px) { .t7 { background-color: #5500aa; } }
@media (min-width: 950px) { .t7 { background-color: #55aa00; } }
}
@media (max-width: 500px), (min-height: 2000px) { .t8 { background-color: #005555; } }
@media (prefers-color-scheme: dark) { .t9 { background-color: #ffffff; } }
@media (min-resolution: 2dppx) { .t9 { background-color: #dddddd; } }
</style>
<link rel="stylesheet" media="(max-width: 900px)" href="css8-skip.css">
<link rel="stylesheet" media="(min-width: 900px)" href="css8-hit.css">
</head><body>
<div class="mq t1">MQ1</div>
<div class="mq t2">MQ2</div>
<div class="mq t3">MQ3</div>
<div class="mq t4">MQ4</div>
<div class="mq t5">MQ5</div>
<div class="mq t6">MQ6</div>
<div class="mq t7">MQ7</div>
<div class="mq t8">MQ8</div>
<div class="mq t9">MQ9</div>
<div class="mq t10">MQ10</div>
</body></html>
"""

CSS8_HIT_CSS = """.t10 { background-color: #aa2222; }
"""

CSS8_SKIP_CSS = """.t10 { background-color: #22aa22; }
.t1 { background-color: #22aa22; }
"""

CSS9A = """<!DOCTYPE html>
<html><head><title>甲页</title><style>
#fr3 { display: grid; grid-template-columns: 1fr 1fr 1fr; width: 900px; }
#fr3 div { height: 50px; }
#a1 { background-color: #aa0000; }
#a2 { background-color: #00aa00; }
#a3 { background-color: #0000aa; }
#rep { display: grid; grid-template-columns: repeat(2, 100px 1fr); gap: 10px 20px; width: 700px; }
#rep div { height: 40px; background-color: #aa5500; }
</style></head><body>
<div id="fr3"><div id="a1">甲一</div><div id="a2">甲二</div><div id="a3">甲三</div></div>
<div id="rep"><div>甲四</div><div>甲五</div><div>甲六</div><div>甲七</div></div>
</body></html>
"""

CSS9B = """<!DOCTYPE html>
<html><head><title>乙页</title><style>
#sp { display: grid; grid-template-columns: 200px 200px 200px; gap: 10px; width: 620px; }
#sp div { background-color: #336699; }
#s1 { grid-column: 1 / span 2; height: 40px; }
#s2 { height: 60px; }
#s3 { height: 30px; }
#s4 { height: 50px; }
#rsp { display: grid; grid-template-columns: 150px 150px; grid-template-rows: 60px 60px; gap: 10px; width: 310px; }
#rsp div { background-color: #996699; }
#t1 { grid-row: 1 / span 2; }
</style></head><body>
<div id="sp"><div id="s1">乙一</div><div id="s2">乙二</div><div id="s3">乙三</div><div id="s4">乙四</div></div>
<div id="rsp"><div id="t1">乙五</div><div id="t2">乙六</div><div id="t3">乙七</div></div>
</body></html>
"""

CSS9C = """<!DOCTYPE html>
<html><head><title>三页</title><style>
#mix { display: grid; grid-template-columns: 25% 1fr 100px; grid-template-rows: 200px; width: 800px; height: 200px; justify-items: center; align-items: center; }
#mix div { background-color: #663399; }
#m1 { width: 100px; height: 40px; }
#m2 { width: 120px; height: 60px; }
#m3 { height: 50px; }
#nest { display: grid; grid-template-columns: 300px 1fr; width: 700px; }
#nest .cell { background-color: #996633; }
#n2 { height: 40px; }
</style></head><body>
<div id="mix"><div id="m1">三一</div><div id="m2">三二</div><div id="m3">三三</div></div>
<div id="nest"><div class="cell" id="n1">三四<br>三五</div><div class="cell" id="n2">三六</div></div>
</body></html>
"""

CSS9D = """<!DOCTYPE html>
<html><head><title>四页</title><style>
#rows { display: grid; grid-template-columns: auto auto; grid-template-rows: 80px 1fr; height: 300px; width: 600px; gap: 10px; }
#rows div { background-color: #339966; }
#r3 { height: 50px; }
#r4 { height: 50px; }
#mm { display: grid; grid-template-columns: minmax(120px, 1fr) 2fr; width: 600px; }
#mm div { height: 44px; background-color: #666600; }
</style></head><body>
<div id="rows"><div id="r1">四一四一</div><div id="r2">四二</div><div id="r3">四三</div><div id="r4">四四</div></div>
<div id="mm"><div>四五</div><div>四六</div></div>
</body></html>
"""

GRID2A = """<!DOCTYPE html>
<html><head><title>GRID2A</title><style>
#nl { display: grid; width: 900px; grid-template-columns: [main-start] 200px [content-start] 300px [content-end] 200px [main-end]; }
#nl div { height: 50px; }
#n1 { grid-column: main-start / content-end; background-color: #aa0000; }
#n2 { grid-column: content-end / main-end; background-color: #00aa00; }
#n3 { grid-column: content-start; background-color: #0000aa; }
#nr { display: grid; width: 400px; grid-template-columns: 200px 200px; grid-template-rows: [top] 60px [mid] 80px [bot]; }
#nr div { background-color: #336699; }
#r1 { grid-row: top / mid; grid-column: 1; }
#r2 { grid-row: mid / bot; grid-column: 2; }
#r3 { grid-row: 2; grid-column: 1; }
</style></head><body>
<div id="nl"><div id="n1">N1</div><div id="n2">N2</div><div id="n3">N3</div></div>
<div id="nr"><div id="r1">R1</div><div id="r2">R2</div><div id="r3">R3</div></div>
</body></html>
"""

GRID2B = """<!DOCTYPE html>
<html><head><title>GRID2B</title><style>
#lay { display: grid; width: 900px; gap: 10px; grid-template-columns: 200px 1fr 200px; grid-template-rows: 60px 120px 60px; grid-template-areas: "head head head" "nav main side" "foot foot foot"; }
.hd { grid-area: head; background-color: #aa0000; }
.nv { grid-area: nav; background-color: #00aa00; }
.mn { grid-area: main; background-color: #0000aa; }
.sd { grid-area: side; background-color: #aa5500; }
.ft { grid-area: foot; background-color: #5500aa; }
#x1 { grid-column: side-start / side-end; grid-row: 1; background-color: #00aaaa; }
</style></head><body>
<div id="lay"><div class="hd">HD</div><div class="nv">NV</div><div class="mn">MN</div><div class="sd">SD</div><div class="ft">FT</div><div id="x1">X1</div></div>
</body></html>
"""

GRID2C = """<!DOCTYPE html>
<html><head><title>GRID2C</title><style>
#bad { display: grid; width: 600px; grid-template-columns: 100px 100px 100px; grid-template-areas: "a a b" "a b b"; }
#bad div { height: 40px; }
#b1 { grid-area: a; background-color: #aa0000; }
#b2 { grid-area: b; background-color: #00aa00; }
#b3 { background-color: #0000aa; }
#spn { display: grid; width: 800px; grid-template-columns: [x] 100px [x] 100px [x] 100px 100px; }
#spn div { height: 40px; }
#p1 { grid-column: x 2 / span x; background-color: #aa0000; }
#p2 { grid-column: span x / 4; background-color: #00aa00; }
#p3 { grid-column: x / x; background-color: #0000aa; }
#p4 { grid-column: 3 / span 2; background-color: #aa5500; }
</style></head><body>
<div id="bad"><div id="b1">B1</div><div id="b2">B2</div><div id="b3">B3</div></div>
<div id="spn"><div id="p1">P1</div><div id="p2">P2</div><div id="p3">P3</div><div id="p4">P4</div></div>
</body></html>
"""

GRID2D = """<!DOCTYPE html>
<html><head><title>GRID2D</title><style>
#ga { display: grid; width: 450px; grid-template-columns: 150px [c2] 150px [c3] 150px; grid-template-rows: 60px 60px 60px; grid-template-areas: "nav nav main" "nav nav main" "foot foot foot"; }
#g1 { grid-area: 1 / 2 / 3 / 4; background-color: #aa0000; }
#g2 { grid-area: main; background-color: #00aa00; }
#g3 { grid-column-start: c2; grid-column-end: c3; grid-row: 3; background-color: #0000aa; }
#g4 { grid-area: 3 / foot-start / 4 / foot-end; background-color: #aa5500; }
#g5 { grid-column: nav-start / nav-end; grid-row: 1; background-color: #00aaaa; }
</style></head><body>
<div id="ga"><div id="g1">G1</div><div id="g2">G2</div><div id="g3">G3</div><div id="g4">G4</div><div id="g5">G5</div></div>
</body></html>
"""

TAB1 = """<!DOCTYPE html>
<html><head><title>Tab One Page</title></head><body>
<h1>Tab One</h1>
<script>
tabmark = "one";
console.log("tabmark set " + tabmark);
</script>
<p>alpha tab one body</p>
""" + "".join(
    f"<p>filler paragraph {i:02d} for the long first tab page</p>\n"
    for i in range(48)) + """
</body></html>
"""

TAB2 = """<!DOCTYPE html>
<html><head><title>Tab Two Page</title></head><body>
<h1>Tab Two</h1>
<p>beta tab two body</p>
</body></html>
"""

TAB3 = """<!DOCTYPE html>
<html><head><title>Tab Three Page</title></head><body>
<h1>Tab Three</h1>
<script>
console.log("tabmark typeof " + (typeof tabmark));
</script>
<p>gamma tab three body</p>
</body></html>
"""

# TAB-S2: kept live pages. keep1 carries every state
# kind the step must preserve - a JS counter on an
# interval (logs each tick with the input's current
# value), a form field the driver types into, a
# painted canvas, and a slow fetch (veryslow.json,
# 6 s) that must pause in the background and deliver
# on return. keep2 proves script isolation and runs
# its own counter. keep3/keep4 fill the live slots
# for the LRU discard leg. keepaudio autoplays the
# 3 s tone: background audio keeps playing while its
# timers pause, so currentTime jumps on return.
KEEP1 = """<!DOCTYPE html>
<html><head><title>Keep One Page</title></head><body>
<h1>Keep One</h1>
<canvas id="cv" width="240" height="120"></canvas>
<form><input id="inp" name="inp" type="text"></form>
<p>keep one body</p>
<script>
keepmark = "one";
var n = 0;
var cx = document.getElementById("cv").getContext("2d");
cx.fillStyle = "#ff0000";
cx.fillRect(0, 0, 240, 120);
console.log("keep1 load");
setInterval(function() {
  n++;
  console.log("keep1 tick " + n + " val=" +
    document.getElementById("inp").value);
}, 500);
fetch("veryslow.json").then(function(r) {
  return r.json();
}).then(function(d) {
  console.log("keep1 slow arrived");
});
</script>
</body></html>
"""

KEEP2 = """<!DOCTYPE html>
<html><head><title>Keep Two Page</title></head><body>
<h1>Keep Two</h1>
<p>keep two body</p>
<script>
var m = 0;
console.log("keep2 load mark=" + (typeof keepmark));
setInterval(function() {
  m++;
  console.log("keep2 tick " + m);
}, 500);
</script>
</body></html>
"""

KEEP3 = """<!DOCTYPE html>
<html><head><title>Keep Three Page</title></head><body>
<h1>Keep Three</h1>
<script>console.log("keep3 load");</script>
</body></html>
"""

KEEP4 = """<!DOCTYPE html>
<html><head><title>Keep Four Page</title></head><body>
<h1>Keep Four</h1>
<script>console.log("keep4 load");</script>
</body></html>
"""

KEEPAUDIO = """<!DOCTYPE html>
<html><head><title>Keep Audio Page</title></head><body>
<h1>Keep Audio</h1>
<audio id="au" src="tone.wav" controls autoplay></audio>
<script>
var au = document.getElementById("au");
console.log("keepaudio load");
au.addEventListener("ended", function() {
  console.log("keepaudio ended ct=" + au.currentTime);
});
setInterval(function() {
  console.log("keepaudio t=" +
    Math.round(au.currentTime * 100) / 100 +
    " paused=" + au.paused);
}, 500);
</script>
</body></html>
"""

CANVAS = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Canvas Page</title>
</head>
<body>
<h1>Canvas 2D</h1>
<p id="out">canvas fixture</p>
<canvas id="cv" width="900" height="1000">FALLBACKXYZ</canvas>
<div id="slot"></div>
<p><img id="im" src="demo.png" width="120" height="80" alt="src"></p>
<div style="height:1600px;background-color:#334155"></div>
<p>canvas end</p>
<script>
function ck(name, cond) {
  console.log("CV " + name + "=" + (cond ? "ok" : "FAIL"));
}
var cv = document.getElementById("cv");
var ctx = cv.getContext("2d");
ck("ctx", !!ctx && typeof ctx.fillRect === "function");
ck("identity", cv.getContext("2d") === ctx);
ck("webgl-null", cv.getContext("webgl") === null);
ck("size", cv.width === 900 && cv.height === 1000);
ck("canvas-backref", ctx.canvas === cv);
ck("defaults", ctx.fillStyle === "#000000" &&
   ctx.globalAlpha === 1 && ctx.lineWidth === 1);
ctx.fillStyle = "notacolor";
ck("badcolor-ignored", ctx.fillStyle === "#000000");
ctx.globalAlpha = 2;
ck("alpha-clamp-ignored", ctx.globalAlpha === 1);
ck("s2-present", typeof cv.toDataURL === "function" &&
   typeof ctx.createLinearGradient === "function" &&
   typeof ctx.getImageData === "function");
var arcErr = "";
try { ctx.beginPath(); ctx.arc(0, 0, -5, 0, 1); }
catch (e) { arcErr = e.name; }
ck("arc-neg-radius", arcErr === "RangeError");

/* the combination picture; the driver samples these
   exact canvas coordinates (origin = magenta corner) */
ctx.fillStyle = "#ffffff";
ctx.fillRect(0, 0, 900, 1000);
ctx.fillStyle = "#ff00ff";
ctx.fillRect(0, 0, 24, 24);
ctx.fillStyle = "red";
ctx.fillRect(40, 40, 120, 80);
ctx.fillStyle = "#00c853";
ctx.fillRect(200, 40, 120, 80);
ctx.fillStyle = "rgb(30, 100, 220)";
ctx.fillRect(360, 40, 120, 80);
ctx.fillStyle = "rgba(255, 128, 0, 0.5)";
ctx.fillRect(520, 40, 120, 80);
ctx.save();
ctx.globalAlpha = 0.5;
ctx.fillStyle = "blue";
ctx.fillRect(680, 40, 120, 80);
ctx.restore();
ck("save-restore-alpha", ctx.globalAlpha === 1);
ctx.lineWidth = 10;
ctx.strokeStyle = "#123456";
ctx.strokeRect(45, 165, 110, 70);
ctx.fillStyle = "purple";
ctx.fillRect(200, 160, 120, 80);
ctx.clearRect(240, 180, 40, 40);
ctx.fillStyle = "teal";
ctx.beginPath();
ctx.arc(420, 200, 50, 0, Math.PI * 2);
ctx.fill();
ctx.fillStyle = "orange";
ctx.beginPath();
ctx.moveTo(520, 240);
ctx.lineTo(640, 240);
ctx.lineTo(580, 150);
ctx.closePath();
ctx.fill();
ctx.strokeStyle = "crimson";
ctx.lineWidth = 12;
ctx.beginPath();
ctx.moveTo(680, 240);
ctx.lineTo(800, 160);
ctx.stroke();
ctx.save();
ctx.translate(40, 300);
ctx.scale(2, 2);
ctx.fillStyle = "limegreen";
ctx.fillRect(0, 0, 60, 40);
ctx.restore();
ctx.fillStyle = "navy";
ctx.fillRect(200, 300, 20, 20);
ctx.save();
ctx.translate(300, 340);
ctx.rotate(Math.PI / 4);
ctx.fillStyle = "gold";
ctx.fillRect(-30, -30, 60, 60);
ctx.restore();
ctx.font = "48px sans-serif";
ck("font", ctx.font === "48px sans-serif");
ctx.fillStyle = "#000000";
ctx.fillText("Canvas \\u753b\\u5e03", 40, 470);
var mw = ctx.measureText("Canvas").width;
ck("measure", mw > 50 && mw < 400);
ctx.strokeStyle = "#0000ff";
ctx.lineWidth = 2;
ctx.strokeText("Stroke", 40, 560);
ctx.textAlign = "center";
ck("align", ctx.textAlign === "center");
ctx.textAlign = "start";

/* script-created canvas, drawn before it is appended */
var c2 = document.createElement("canvas");
c2.width = 200;
c2.height = 100;
var x2 = c2.getContext("2d");
x2.fillStyle = "#00bfff";
x2.fillRect(0, 0, 200, 100);
document.getElementById("slot").appendChild(c2);
ck("created-size", c2.width === 200 && c2.height === 100);

/* resize resets bitmap + context state */
var rz = document.createElement("canvas");
rz.width = 100;
rz.height = 100;
var xr = rz.getContext("2d");
xr.fillStyle = "red";
xr.fillRect(0, 0, 100, 100);
rz.width = 50;
ck("resize-reset", rz.width === 50 && rz.height === 100 &&
   xr.fillStyle === "#000000");
xr.fillStyle = "#00ff00";
xr.fillRect(0, 0, 50, 100);
document.getElementById("slot").appendChild(rz);

/* drawImage: the source image decodes asynchronously,
   so redraw on a poll until the final DONE2 */
var off = document.createElement("canvas");
off.width = 60;
off.height = 60;
var xo = off.getContext("2d");
xo.fillStyle = "#ff1493";
xo.fillRect(0, 0, 60, 60);
var im = document.getElementById("im");
function drawImgs() {
  ctx.drawImage(im, 40, 600, 240, 160);
  ctx.drawImage(im, 0, 0, 120, 60, 360, 600, 120, 60);
  ctx.drawImage(off, 520, 600);
}
drawImgs();
var polls = 0;
var iv = setInterval(function() {
  drawImgs();
  polls++;
  if (polls >= 8) {
    clearInterval(iv);
    console.log("CV DONE2");
  }
}, 250);

/* a DOM mutation forces a relayout; the drawn surface
   must survive it (keyed by node, not by line) */
setTimeout(function() {
  document.getElementById("out").textContent =
    "canvas fixture relaid";
  setTimeout(function() {
    console.log("CV RELAYOUT");
  }, 400);
}, 600);
console.log("CV DONE");
</script>
</body>
</html>
"""

CANVAS2 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Canvas2 Page</title>
</head>
<body>
<h1>Canvas 2D S2</h1>
<p id="out">canvas2 fixture</p>
<canvas id="cv" width="900" height="1000">FALLBACKXYZ</canvas>
<p><img id="im" src="demo.png" width="120" height="80" alt="src"></p>
<p>canvas2 end</p>
<script>
function ck(name, cond) {
  console.log("CV2 " + name + "=" + (cond ? "ok" : "FAIL"));
}
var cv = document.getElementById("cv");
var ctx = cv.getContext("2d");

/* --- API checks --- */
var g0 = ctx.createLinearGradient(0, 0, 100, 0);
ck("grad-type", typeof ctx.createLinearGradient ===
   "function" && g0 instanceof CanvasGradient &&
   typeof g0.addColorStop === "function");
var e1 = "", e2 = "";
try { g0.addColorStop(1.5, "red"); } catch (e) { e1 = e.name; }
try { g0.addColorStop(0, "notacolor"); }
catch (e) { e2 = e.name; }
ck("stop-errs", e1 === "RangeError" && e2 === "SyntaxError");
g0.addColorStop(0, "red");
g0.addColorStop(1, "blue");
ctx.fillStyle = g0;
var assignOk = ctx.fillStyle === g0;
ctx.fillStyle = "red";
ck("grad-assign", assignOk && ctx.fillStyle === "red");
var e3 = "";
try { ctx.createRadialGradient(0, 0, -1, 0, 0, 10); }
catch (e) { e3 = e.name; }
ck("radial-neg", e3 === "RangeError");

/* pattern source: 40x40 four quadrants */
var tile = document.createElement("canvas");
tile.width = 40;
tile.height = 40;
var tx = tile.getContext("2d");
tx.fillStyle = "#ff0000"; tx.fillRect(0, 0, 20, 20);
tx.fillStyle = "#00c800"; tx.fillRect(20, 0, 20, 20);
tx.fillStyle = "#0000ff"; tx.fillRect(0, 20, 20, 20);
tx.fillStyle = "#ffd700"; tx.fillRect(20, 20, 20, 20);
var pat = ctx.createPattern(tile, "repeat");
ctx.fillStyle = pat;
var patOk = pat instanceof CanvasPattern &&
            ctx.fillStyle === pat;
ctx.fillStyle = "red";
ck("pattern-type", patOk);
ck("pattern-settransform",
   typeof pat.setTransform === "function");
var e4 = "";
try { ctx.createPattern(tile, "tile-x"); }
catch (e) { e4 = e.name; }
ck("pattern-bad-rep", e4 === "SyntaxError");
var noimg = document.createElement("img");
ck("pattern-img-null",
   ctx.createPattern(noimg, "repeat") === null);

/* ImageData family */
var id0 = new ImageData(4, 3);
ck("imagedata-ctor", id0.width === 4 && id0.height === 3 &&
   id0.data.length === 48 &&
   id0.data instanceof Uint8ClampedArray &&
   id0.data[0] === 0 && id0 instanceof ImageData);
var id1 = new ImageData(
  new Uint8ClampedArray([255,0,0,255, 0,255,0,255,
                         0,0,255,255, 9,8,7,6]), 2, 2);
ck("imagedata-data-ctor", id1.width === 2 &&
   id1.height === 2 && id1.data[12] === 9 &&
   id1.data[15] === 6);
var id2 = ctx.createImageData(5, 2);
var id3 = ctx.createImageData(id1);
ck("create-imagedata", id2.width === 5 && id2.height === 2 &&
   id2.data.length === 40 && id3.width === 2 &&
   id3.height === 2 && id3.data[0] === 0);

/* pixel read/write on an offscreen canvas */
var off = document.createElement("canvas");
off.width = 60;
off.height = 60;
var ox = off.getContext("2d");
ox.fillStyle = "#ff0000";
ox.fillRect(0, 0, 60, 60);
var px1 = ox.getImageData(10, 10, 1, 1).data;
var craft = new ImageData(2, 1);
craft.data[0] = 10; craft.data[1] = 20;
craft.data[2] = 30; craft.data[3] = 40;
craft.data[4] = 200; craft.data[5] = 150;
craft.data[6] = 100; craft.data[7] = 255;
ox.putImageData(craft, 20, 20);
var px2 = ox.getImageData(20, 20, 2, 1).data;
ck("get-put", px1[0] === 255 && px1[1] === 0 &&
   px1[3] === 255 && px2[0] === 10 && px2[1] === 20 &&
   px2[2] === 30 && px2[3] === 40 && px2[4] === 200 &&
   px2[7] === 255);
var oob = ox.getImageData(-2, -2, 4, 4).data;
ck("get-oob", oob[3] === 0 &&
   oob[(2 * 4 + 2) * 4] === 255 &&
   oob[(2 * 4 + 2) * 4 + 3] === 255);
var neg = ox.getImageData(12, 12, -4, -4);
ck("get-neg-flip", neg.width === 4 && neg.height === 4 &&
   neg.data[0] === 255);
var e5 = "";
try { ox.getImageData(0, 0, 0, 4); } catch (e) { e5 = e.name; }
ck("get-zero-err", e5 === "RangeError");
/* dirty rect: only the right pixel of craft lands */
ox.fillStyle = "#0000ff";
ox.fillRect(30, 30, 10, 10);
ox.putImageData(craft, 30, 30, 1, 0, 1, 1);
var px3 = ox.getImageData(30, 30, 2, 1).data;
ck("put-dirty", px3[2] === 255 && px3[3] === 255 &&
   px3[4] === 200 && px3[5] === 150);
/* putImageData ignores transform and clip */
ox.save();
ox.translate(50, 50);
ox.beginPath();
ox.rect(0, 0, 5, 5);
ox.clip();
var one = new ImageData(1, 1);
one.data[0] = 1; one.data[1] = 2;
one.data[2] = 3; one.data[3] = 255;
ox.putImageData(one, 40, 40);
ox.restore();
var px4 = ox.getImageData(40, 40, 1, 1).data;
ck("put-ignores-clip-transform", px4[0] === 1 &&
   px4[1] === 2 && px4[2] === 3);
/* clip state + restore, read back through getImageData */
ox.fillStyle = "#ffffff";
ox.fillRect(0, 0, 60, 60);
ox.save();
ox.beginPath();
ox.rect(0, 0, 30, 60);
ox.clip();
ox.fillStyle = "#00c800";
ox.fillRect(0, 0, 60, 60);
ox.restore();
var inPx = ox.getImageData(10, 10, 1, 1).data;
var outPx = ox.getImageData(50, 10, 1, 1).data;
ox.fillStyle = "#0000ff";
ox.fillRect(40, 0, 20, 60);
var outPx2 = ox.getImageData(50, 10, 1, 1).data;
ck("clip-state", inPx[1] === 200 && outPx[0] === 255 &&
   outPx[1] === 255 && outPx2[2] === 255 &&
   outPx2[0] === 0);
/* a gradient with no stops paints nothing */
ox.fillStyle = "#ffffff";
ox.fillRect(0, 0, 60, 60);
ox.fillStyle = ox.createLinearGradient(0, 0, 60, 0);
ox.fillRect(0, 0, 60, 60);
var nsPx = ox.getImageData(30, 30, 1, 1).data;
ck("grad-nostops", nsPx[0] === 255 && nsPx[1] === 255 &&
   nsPx[2] === 255);

/* --- the combination picture --- */
ctx.fillStyle = "#ffffff";
ctx.fillRect(0, 0, 900, 1000);
ctx.fillStyle = "#ff00ff";
ctx.fillRect(0, 0, 24, 24);
/* linear red->blue */
var lg = ctx.createLinearGradient(40, 0, 440, 0);
lg.addColorStop(0, "red");
lg.addColorStop(1, "blue");
ctx.fillStyle = lg;
ctx.fillRect(40, 40, 400, 80);
/* premultiplied: transparent red -> opaque blue */
var pg = ctx.createLinearGradient(480, 0, 880, 0);
pg.addColorStop(0, "rgba(255,0,0,0)");
pg.addColorStop(1, "rgba(0,0,255,1)");
ctx.fillStyle = pg;
ctx.fillRect(480, 40, 400, 80);
/* radial red->blue */
var rg = ctx.createRadialGradient(140, 260, 0, 140, 260, 100);
rg.addColorStop(0, "red");
rg.addColorStop(1, "blue");
ctx.fillStyle = rg;
ctx.fillRect(40, 160, 200, 200);
/* gradient stroke */
var sg = ctx.createLinearGradient(300, 0, 500, 0);
sg.addColorStop(0, "black");
sg.addColorStop(1, "white");
ctx.strokeStyle = sg;
ctx.lineWidth = 20;
ctx.strokeRect(300, 180, 200, 120);
/* pattern repeat (canvas source) */
ctx.save();
ctx.translate(560, 160);
ctx.fillStyle = pat;
ctx.fillRect(0, 0, 240, 200);
ctx.restore();
/* pattern repeat-x */
ctx.save();
ctx.translate(40, 400);
ctx.fillStyle = ctx.createPattern(tile, "repeat-x");
ctx.fillRect(0, 0, 400, 120);
ctx.restore();
/* pattern no-repeat */
ctx.save();
ctx.translate(480, 400);
ctx.fillStyle = ctx.createPattern(tile, "no-repeat");
ctx.fillRect(0, 0, 400, 120);
ctx.restore();
/* clip: circle */
ctx.save();
ctx.beginPath();
ctx.arc(700, 640, 80, 0, Math.PI * 2);
ctx.clip();
ctx.fillStyle = "#00c800";
ctx.fillRect(600, 540, 200, 200);
ctx.restore();
/* clip: intersect rect + circle */
ctx.save();
ctx.beginPath();
ctx.rect(40, 760, 200, 120);
ctx.clip();
ctx.beginPath();
ctx.arc(140, 820, 100, 0, Math.PI * 2);
ctx.clip();
ctx.fillStyle = "purple";
ctx.fillRect(0, 720, 300, 200);
ctx.restore();
/* clip: evenodd hole */
ctx.save();
ctx.beginPath();
ctx.rect(320, 760, 200, 120);
ctx.rect(370, 790, 100, 60);
ctx.clip("evenodd");
ctx.fillStyle = "orange";
ctx.fillRect(320, 760, 200, 120);
ctx.restore();
/* multi-stop gradient */
var mg = ctx.createLinearGradient(560, 0, 880, 0);
mg.addColorStop(0, "red");
mg.addColorStop(0.5, "#00c800");
mg.addColorStop(1, "blue");
ctx.fillStyle = mg;
ctx.fillRect(560, 760, 320, 120);

/* pattern from <img> decodes async: redraw on a poll */
var im = document.getElementById("im");
function drawImgPat() {
  var p = ctx.createPattern(im, "repeat");
  if (!p)
    return;
  ctx.save();
  ctx.translate(40, 560);
  ctx.fillStyle = p;
  ctx.fillRect(0, 0, 480, 160);
  ctx.restore();
}
drawImgPat();
var polls = 0;
var iv = setInterval(function() {
  drawImgPat();
  polls++;
  if (polls >= 8) {
    clearInterval(iv);
    asyncLegs();
  }
}, 250);

/* --- export legs --- */
function b64head(s, n) {
  var tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZ" +
            "abcdefghijklmnopqrstuvwxyz0123456789+/";
  var out = [], acc = 0, bits = 0, i, v;
  for (i = 0; i < s.length && out.length < n; i++) {
    v = tab.indexOf(s[i]);
    if (v < 0)
      break;
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push((acc >> bits) & 255);
    }
  }
  return out;
}
var exp = document.createElement("canvas");
exp.width = 16;
exp.height = 12;
var ex = exp.getContext("2d");
ex.fillStyle = "#ffffff";
ex.fillRect(0, 0, 16, 12);
var eg = ex.createLinearGradient(0, 0, 16, 0);
eg.addColorStop(0, "red");
eg.addColorStop(1, "blue");
ex.fillStyle = eg;
ex.fillRect(0, 0, 16, 12);
ex.fillStyle = "#00c800";
ex.fillRect(0, 9, 6, 3);
var durl = exp.toDataURL();
var head = b64head(durl.substring(22), 32);
ck("dataurl-png",
   durl.substring(0, 22) === "data:image/png;base64," &&
   head[0] === 137 && head[1] === 80 && head[2] === 78 &&
   head[3] === 71 && head[16] === 0 && head[19] === 16 &&
   head[23] === 12);
var blob0 = new Blob(["hello"], {type: "text/plain"});
ck("blob-ctor", blob0.size === 5 &&
   blob0.type === "text/plain" && blob0 instanceof Blob);

function asyncLegs() {
  blob0.text().then(function(t) {
    ck("blob-text", t === "hello");
    exp.toBlob(function(b) {
      b.arrayBuffer().then(function(ab) {
        var u = new Uint8Array(ab);
        ck("toblob", b.type === "image/png" &&
           b.size > 100 && u[0] === 137 && u[1] === 80 &&
           u[2] === 78 && u[3] === 71);
        fetch("/canvas2-png", {method: "POST",
                                body: durl})
          .then(function(r) {
            ck("upload", r.status === 200);
            console.log("CV2 DONE");
          })
          .catch(function(e) {
            ck("upload", false);
            console.log("CV2 DONE");
          });
      });
    });
  });
}
console.log("CV2 DRAWN");
</script>
</body>
</html>
"""

CANVAS3 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Canvas3 Page</title>
</head>
<body>
<h1>Canvas 2D S3</h1>
<p id="out">canvas3 fixture</p>
<canvas id="cv" width="900" height="1000">FALLBACKXYZ</canvas>
<p>canvas3 end</p>
<script>
function ck(name, cond) {
  console.log("CV3 " + name + "=" + (cond ? "ok" : "FAIL"));
}
var cv = document.getElementById("cv");
var ctx = cv.getContext("2d");
function mk(w, h) {
  var c = document.createElement("canvas");
  c.width = w; c.height = h;
  return [c, c.getContext("2d")];
}
function px(g, x, y) {
  var d = g.getImageData(x, y, 1, 1).data;
  return [d[0], d[1], d[2], d[3]];
}
function near(a, b, tol) {
  return Math.abs(a[0]-b[0]) <= tol &&
         Math.abs(a[1]-b[1]) <= tol &&
         Math.abs(a[2]-b[2]) <= tol &&
         Math.abs(a[3]-b[3]) <= tol;
}

/* --- API checks --- */
ck("defaults", ctx.globalCompositeOperation ===
     "source-over" &&
   ctx.shadowColor === "rgba(0, 0, 0, 0)" &&
   ctx.shadowBlur === 0 && ctx.shadowOffsetX === 0 &&
   ctx.shadowOffsetY === 0);
ctx.globalCompositeOperation = "multiply";
var compOk = ctx.globalCompositeOperation === "multiply";
ctx.globalCompositeOperation = "bogus-op";
ck("comp-set", compOk &&
   ctx.globalCompositeOperation === "multiply");
ctx.globalCompositeOperation = "source-over";
ctx.shadowColor = "rgba(10, 20, 30, 0.5)";
ctx.shadowBlur = 12;
ctx.shadowOffsetX = 3;
ctx.shadowOffsetY = -4;
var shOk = ctx.shadowColor === "rgba(10, 20, 30, 0.5)" &&
  ctx.shadowBlur === 12 && ctx.shadowOffsetX === 3 &&
  ctx.shadowOffsetY === -4;
ctx.shadowBlur = -5;
ctx.shadowColor = "notacolor";
ck("shadow-props", shOk && ctx.shadowBlur === 12 &&
   ctx.shadowColor === "rgba(10, 20, 30, 0.5)");
ctx.save();
ctx.shadowBlur = 30;
ctx.shadowColor = "red";
ctx.globalCompositeOperation = "screen";
ctx.restore();
ck("shadow-save-restore", ctx.shadowBlur === 12 &&
   ctx.shadowColor === "rgba(10, 20, 30, 0.5)" &&
   ctx.globalCompositeOperation === "source-over");
ctx.shadowColor = "rgba(0, 0, 0, 0)";
ctx.shadowBlur = 0;
ctx.shadowOffsetX = 0;
ctx.shadowOffsetY = 0;

ck("path2d-type", typeof Path2D === "function" &&
   new Path2D() instanceof Path2D &&
   typeof Path2D.prototype.addPath === "function" &&
   typeof Path2D.prototype.arc === "function" &&
   typeof Path2D.prototype.rect === "function");

/* copy constructor independence */
var pc0 = new Path2D();
pc0.rect(0, 0, 40, 40);
var pc1 = new Path2D(pc0);
pc0.rect(60, 0, 40, 40);
var t1 = mk(120, 60), g1 = t1[1];
g1.fillStyle = "#ff0000";
g1.fill(pc1);
ck("path2d-copy", near(px(g1, 20, 20), [255,0,0,255], 3) &&
   px(g1, 80, 20)[3] === 0);

/* SVG string constructor + errors */
var ps = new Path2D("M5 45 L25 5 L45 45 Z");
var t2 = mk(60, 60), g2 = t2[1];
g2.fillStyle = "#0000ff";
g2.fill(ps);
var eSvg = "";
try { new Path2D("M 10 10 X 5"); } catch (e) {
  eSvg = e.name;
}
var eArg = "";
try { new Path2D(42); } catch (e) { eArg = e.name; }
ck("path2d-svg", near(px(g2, 25, 35), [0,0,255,255], 3) &&
   px(g2, 5, 5)[3] === 0 && eSvg === "SyntaxError" &&
   eArg === "TypeError");

/* relative + H/V + curve commands */
var pr = new Path2D(
  "m5 5 h40 v40 h-40 z M55 45 q10 -40 20 0 z");
var t3 = mk(90, 60), g3 = t3[1];
g3.fillStyle = "#00c800";
g3.fill(pr);
ck("path2d-svg-rel",
   near(px(g3, 25, 25), [0,200,0,255], 3) &&
   near(px(g3, 65, 40), [0,200,0,255], 3) &&
   px(g3, 65, 10)[3] === 0);

/* addPath with transform + error */
var pa = new Path2D();
pa.rect(0, 0, 30, 30);
var pb2 = new Path2D();
pb2.rect(0, 0, 30, 30);
pa.addPath(pb2, {a:1, b:0, c:0, d:1, e:50, f:10});
var t4 = mk(100, 60), g4 = t4[1];
g4.fillStyle = "#ff00ff";
g4.fill(pa);
var eAdd = "";
try { pa.addPath({}); } catch (e) { eAdd = e.name; }
ck("addpath", near(px(g4, 15, 15), [255,0,255,255], 3) &&
   near(px(g4, 65, 25), [255,0,255,255], 3) &&
   px(g4, 40, 15)[3] === 0 && eAdd === "TypeError");

/* isPointInPath: current, Path2D, evenodd, transform */
var t5 = mk(150, 150), g5 = t5[1];
g5.beginPath();
g5.rect(10, 10, 80, 80);
var pd = new Path2D();
pd.rect(0, 0, 100, 100);
pd.rect(30, 30, 40, 40);
var ipOk = g5.isPointInPath(50, 50) &&
  !g5.isPointInPath(150, 50) &&
  g5.isPointInPath(pd, 15, 15) &&
  g5.isPointInPath(pd, 50, 50) &&
  !g5.isPointInPath(pd, 50, 50, "evenodd") &&
  g5.isPointInPath(pd, 15, 15, "evenodd");
g5.save();
g5.translate(100, 0);
ipOk = ipOk && g5.isPointInPath(pd, 150, 50) &&
  !g5.isPointInPath(pd, 50, 50);
g5.restore();
ck("ispoint", ipOk);

/* isPointInStroke */
g5.lineWidth = 10;
var ring = new Path2D();
ring.arc(75, 75, 40, 0, 6.283185307);
ck("ispoint-stroke", g5.isPointInStroke(ring, 115, 75) &&
   !g5.isPointInStroke(ring, 75, 75) &&
   !g5.isPointInStroke(ring, 145, 75));

/* erase-outside ops on offscreens */
function eraseLeg(op) {
  var t = mk(80, 80), g = t[1];
  g.fillStyle = "rgb(200, 100, 50)";
  g.fillRect(0, 0, 80, 80);
  g.globalCompositeOperation = op;
  g.fillStyle = "rgba(50, 150, 220, 0.6)";
  g.fillRect(20, 20, 40, 40);
  return g;
}
var gd = eraseLeg("destination-in");
ck("destination-in",
   near(px(gd, 40, 40), [200,100,50,153], 6) &&
   px(gd, 5, 5)[3] === 0);
var gc = eraseLeg("copy");
ck("copy-op", near(px(gc, 40, 40), [50,150,220,153], 6) &&
   px(gc, 5, 5)[3] === 0);
var gs = eraseLeg("source-in");
ck("source-in", near(px(gs, 40, 40), [50,150,220,153], 6) &&
   px(gs, 5, 5)[3] === 0);
var ga = eraseLeg("destination-atop");
ck("destination-atop", px(ga, 5, 5)[3] === 0 &&
   px(ga, 40, 40)[3] > 140 && px(ga, 40, 40)[3] < 170);

/* clearRect ignores composite op and shadow */
var t6 = mk(60, 60), g6 = t6[1];
g6.fillStyle = "#ff0000";
g6.fillRect(0, 0, 60, 60);
g6.globalCompositeOperation = "multiply";
g6.shadowColor = "black";
g6.shadowOffsetX = 10;
g6.clearRect(10, 10, 20, 20);
ck("clearrect-comp", px(g6, 20, 20)[3] === 0 &&
   near(px(g6, 45, 45), [255,0,0,255], 3) &&
   px(g6, 55, 55)[3] === 255);

/* formula spot checks, opaque src */
var t7 = mk(40, 40), g7 = t7[1];
g7.fillStyle = "rgb(200, 100, 50)";
g7.fillRect(0, 0, 40, 40);
g7.globalCompositeOperation = "multiply";
g7.fillStyle = "rgb(50, 150, 220)";
g7.fillRect(0, 0, 40, 40);
ck("multiply-formula",
   near(px(g7, 20, 20), [39,59,43,255], 3));
var t8 = mk(40, 40), g8 = t8[1];
g8.fillStyle = "rgb(200, 100, 50)";
g8.fillRect(0, 0, 40, 40);
g8.globalCompositeOperation = "lighter";
g8.fillStyle = "rgb(100, 200, 100)";
g8.fillRect(0, 0, 40, 40);
ck("lighter-clamp",
   near(px(g8, 20, 20), [255,255,150,255], 3));

/* shadow mask alpha follows shape alpha */
var t9 = mk(120, 80), g9 = t9[1];
g9.fillStyle = "rgba(0, 0, 255, 0.5)";
g9.shadowColor = "rgba(0, 0, 0, 1)";
g9.shadowOffsetX = 30;
g9.fillRect(10, 10, 50, 50);
var shPx = px(g9, 80, 35);
ck("shadow-alpha-mask", shPx[3] > 110 && shPx[3] < 145 &&
   shPx[0] < 20 && shPx[2] < 20);

/* fill(path, evenodd) hole + clip(path) + stroke(path) */
var t10 = mk(110, 110), g10 = t10[1];
g10.fillStyle = "#34495e";
g10.fill(pd, "evenodd");
ck("fill-path-evenodd", px(g10, 50, 50)[3] === 0 &&
   near(px(g10, 15, 15), [52,73,94,255], 3));
var t11 = mk(110, 110), g11 = t11[1];
var pclip = new Path2D();
pclip.arc(60, 60, 40, 0, 6.283185307);
g11.save();
g11.clip(pclip);
g11.fillStyle = "#f39c12";
g11.fillRect(0, 0, 110, 110);
g11.restore();
ck("clip-path", near(px(g11, 60, 60), [243,156,18,255], 3) &&
   px(g11, 5, 5)[3] === 0);
var t12 = mk(110, 110), g12 = t12[1];
g12.strokeStyle = "#16a085";
g12.lineWidth = 10;
var pring = new Path2D();
pring.arc(60, 60, 40, 0, 6.283185307);
g12.stroke(pring);
ck("stroke-path", near(px(g12, 100, 60), [22,160,133,255], 4) &&
   px(g12, 60, 60)[3] === 0);

var eArc = "";
try { new Path2D().arc(0, 0, -1, 0, 1); }
catch (e) { eArc = e.name; }
ck("path2d-arc-neg", eArc === "RangeError");
ctx.shadowBlur = 500;
ck("shadow-blur-getter", ctx.shadowBlur === 500);
ctx.shadowBlur = 0;

/* --- combination picture --- */
ctx.fillStyle = "#ffffff";
ctx.fillRect(0, 0, 900, 1000);
ctx.clearRect(855, 15, 35, 35);
ctx.fillStyle = "#ff00ff";
ctx.fillRect(0, 0, 24, 24);

/* Row A: composite grid, 22 ops (erase-outside four are
   covered by the offscreen legs above) */
var ops = ["source-over","source-out","source-atop",
  "destination-over","destination-out","lighter","xor",
  "multiply","screen","overlay","darken","lighten",
  "color-dodge","color-burn","hard-light","soft-light",
  "difference","exclusion","hue","saturation","color",
  "luminosity"];
for (var i = 0; i < ops.length; i++) {
  var col = i % 8, row = (i / 8) | 0;
  var cx0 = 12 + col * 110, cy0 = 40 + row * 78;
  ctx.globalCompositeOperation = "source-over";
  ctx.fillStyle = "rgb(200, 100, 50)";
  ctx.fillRect(cx0 + 6, cy0 + 6, 96, 64);
  ctx.globalCompositeOperation = ops[i];
  ctx.fillStyle = "rgba(50, 150, 220, 0.6)";
  ctx.fillRect(cx0 + 6, cy0 + 6, 96, 64);
}
ctx.globalCompositeOperation = "source-over";

/* Row B: shadows */
ctx.fillStyle = "#3366cc";
ctx.shadowColor = "rgba(0, 0, 0, 0.5)";
ctx.shadowBlur = 0;
ctx.shadowOffsetX = 24;
ctx.shadowOffsetY = 18;
ctx.fillRect(60, 320, 120, 80);
ctx.fillStyle = "#cc3333";
ctx.shadowColor = "rgba(0, 0, 0, 0.6)";
ctx.shadowBlur = 20;
ctx.shadowOffsetX = 40;
ctx.shadowOffsetY = 0;
ctx.fillRect(300, 320, 120, 80);
ctx.fillStyle = "rgba(0, 180, 0, 0.5)";
ctx.shadowColor = "rgba(0, 0, 0, 1)";
ctx.shadowBlur = 0;
ctx.shadowOffsetX = 16;
ctx.shadowOffsetY = 12;
ctx.fillRect(540, 320, 100, 80);
ctx.fillStyle = "#8844aa";
ctx.shadowColor = "rgba(0, 0, 0, 0)";
ctx.shadowBlur = 10;
ctx.shadowOffsetX = 20;
ctx.shadowOffsetY = 20;
ctx.fillRect(700, 320, 100, 80);
/* text shadow */
ctx.font = "48px sans-serif";
ctx.fillStyle = "#222222";
ctx.shadowColor = "rgba(255, 0, 0, 0.8)";
ctx.shadowBlur = 0;
ctx.shadowOffsetX = 6;
ctx.shadowOffsetY = 6;
ctx.fillText("Hi", 60, 480);
/* drawImage shadow */
var tile = document.createElement("canvas");
tile.width = 60; tile.height = 60;
var tctx = tile.getContext("2d");
tctx.fillStyle = "#0000ff";
tctx.fillRect(0, 0, 60, 60);
ctx.shadowColor = "rgba(0, 0, 0, 0.5)";
ctx.shadowOffsetX = 14;
ctx.shadowOffsetY = 10;
ctx.drawImage(tile, 300, 430);
/* shadow under clip */
ctx.save();
ctx.beginPath();
ctx.rect(520, 430, 80, 80);
ctx.clip();
ctx.fillStyle = "#00aa00";
ctx.shadowColor = "rgba(0, 0, 0, 0.5)";
ctx.shadowBlur = 0;
ctx.shadowOffsetX = 30;
ctx.shadowOffsetY = 0;
ctx.fillRect(520, 430, 60, 60);
ctx.restore();
ctx.shadowColor = "rgba(0, 0, 0, 0)";
ctx.shadowBlur = 0;
ctx.shadowOffsetX = 0;
ctx.shadowOffsetY = 0;

/* Row C: Path2D picture */
var prect = new Path2D();
prect.moveTo(0, 0);
prect.lineTo(70, 0);
prect.lineTo(70, 50);
prect.lineTo(0, 50);
prect.closePath();
ctx.save();
ctx.translate(60, 560);
ctx.fillStyle = "#e67e22";
ctx.fill(prect);
ctx.restore();
ctx.save();
ctx.translate(160, 560);
ctx.fillStyle = "#2980b9";
ctx.fill(prect);
ctx.restore();
var pcirc = new Path2D();
pcirc.arc(0, 0, 35, 0, 6.283185307);
ctx.save();
ctx.translate(320, 600);
ctx.strokeStyle = "#16a085";
ctx.lineWidth = 10;
ctx.stroke(pcirc);
ctx.restore();
var ptri = new Path2D("M0 50 L40 0 L80 50 Z");
ctx.save();
ctx.translate(420, 560);
ctx.fillStyle = "#8e44ad";
ctx.fill(ptri);
ctx.restore();
var parc = new Path2D(
  "m0 25 a25 25 0 1 1 50 0 a25 25 0 1 1 -50 0 z");
ctx.save();
ctx.translate(560, 560);
ctx.fillStyle = "#c0392b";
ctx.fill(parc);
ctx.restore();
var padd = new Path2D();
padd.rect(0, 0, 40, 40);
var padd2 = new Path2D();
padd2.rect(0, 0, 40, 40);
padd.addPath(padd2, {a:1, b:0, c:0, d:1, e:60, f:0});
ctx.save();
ctx.translate(680, 560);
ctx.fillStyle = "#27ae60";
ctx.fill(padd);
ctx.restore();
ctx.save();
ctx.translate(120, 700);
var pclip2 = new Path2D();
pclip2.arc(0, 0, 40, 0, 6.283185307);
ctx.clip(pclip2);
ctx.fillStyle = "#f39c12";
ctx.fillRect(-60, -60, 120, 120);
ctx.restore();
ctx.save();
ctx.translate(280, 660);
ctx.fillStyle = "#34495e";
ctx.fill(pd, "evenodd");
ctx.restore();

/* Row D: destination-over ring + globalAlpha shadow */
ctx.clearRect(495, 635, 130, 130);
ctx.fillStyle = "#ff0000";
ctx.fillRect(520, 660, 80, 80);
ctx.globalCompositeOperation = "destination-over";
ctx.fillStyle = "#0000ff";
ctx.fillRect(500, 640, 120, 120);
ctx.globalCompositeOperation = "source-over";
ctx.globalAlpha = 0.5;
ctx.fillStyle = "#0055aa";
ctx.shadowColor = "rgba(0, 0, 0, 1)";
ctx.shadowOffsetX = 18;
ctx.shadowOffsetY = 14;
ctx.fillRect(700, 660, 90, 70);
ctx.globalAlpha = 1;
ctx.shadowColor = "rgba(0, 0, 0, 0)";
ctx.shadowOffsetX = 0;
ctx.shadowOffsetY = 0;

console.log("CV3 DONE");
</script>
</body>
</html>
"""

STORAGE = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Storage Page</title>
</head>
<body>
<h1>Web Storage</h1>
<p id="out">storage fixture</p>
<script>
var phase = (location.href.split("p=")[1] || "1").split("&")[0];
function log(s) { console.log("ST" + phase + " " + s); }
function ck(name, cond) { log(name + "=" + (cond ? "ok" : "FAIL")); }
var L = localStorage, S = sessionStorage;
if (phase === "1") {
  ck("typeof", typeof L === "object" && typeof S === "object");
  ck("instanceof", L instanceof Storage && S instanceof Storage);
  ck("identity", L === window.localStorage && L !== S);
  var ctorErr = "";
  try { Storage(); } catch (e) { ctorErr = e.name; }
  ck("ctor", ctorErr === "TypeError");
  L.clear(); S.clear();
  ck("empty", L.length === 0 && S.length === 0);
  L.setItem("alpha", "one");
  L.setItem("beta", "two");
  ck("get", L.getItem("alpha") === "one" && L.getItem("beta") === "two");
  ck("len", L.length === 2);
  ck("keyorder", L.key(0) === "alpha" && L.key(1) === "beta");
  ck("keyoob", L.key(2) === null && L.key(-1) === null && L.key(1.9) === "beta");
  L.setItem("beta", "2");
  ck("update", L.length === 2 && L.key(1) === "beta" && L.getItem("beta") === "2");
  L.setItem(42, true);
  L.setItem("nul", null);
  L.setItem("und", undefined);
  ck("stringify", L.getItem("42") === "true" && L.getItem("nul") === "null" &&
     L.getItem("und") === "undefined" && L.length === 5);
  L.removeItem("42"); L.removeItem("nul"); L.removeItem("und");
  ck("remove", L.length === 2 && L.getItem("42") === null);
  ck("missing", L.getItem("nope") === null);
  L.removeItem("nope");
  ck("removemissing", L.length === 2);
  L.foo = "bar";
  ck("named", L.foo === "bar" && L.getItem("foo") === "bar" && ("foo" in L));
  ck("keys", Object.keys(L).join(",") === "alpha,beta,foo");
  delete L.foo;
  ck("namedel", L.getItem("foo") === null && !("foo" in L) && L.length === 2);
  L.setItem("length", "x");
  ck("shadow", typeof L.length === "number" && L.length === 3 &&
     L.getItem("length") === "x");
  L.removeItem("length");
  var argcErr = "";
  try { L.getItem(); } catch (e) { argcErr = e.name; }
  var argcErr2 = "";
  try { L.setItem("a"); } catch (e) { argcErr2 = e.name; }
  ck("argc", argcErr === "TypeError" && argcErr2 === "TypeError");
  S.setItem("skey", "sval");
  ck("session", S.getItem("skey") === "sval" && S.length === 1 &&
     L.getItem("skey") === null);
  var big = "";
  for (var i = 0; i < 4000; i++) big += "x";
  L.setItem("big", big);
  ck("bigok", L.getItem("big").length === 4000);
  var qErr = "", qCode = 0;
  try { L.setItem("big2", big.substring(0, 200)); }
  catch (e) { qErr = e.name; qCode = e.code; }
  ck("quota", qErr === "QuotaExceededError" && qCode === 22 &&
     L.getItem("big2") === null);
  var qErr2 = "";
  try { L.setItem("huge", big + big.substring(0, 1000)); }
  catch (e) { qErr2 = e.name; }
  ck("quota2", qErr2 === "QuotaExceededError" && L.getItem("huge") === null);
  L.removeItem("big");
  ck("bigdel", L.length === 2);
  S.setItem("tmp", "1");
  S.clear();
  ck("clear", S.length === 0 && S.getItem("skey") === null);
  S.setItem("skey", "sval");
  document.getElementById("out").textContent = "phase1 alpha=" + L.getItem("alpha");
} else if (phase === "x") {
  ck("isolated", L.getItem("alpha") === null && L.length === 0);
  ck("sessiso", S.getItem("skey") === null && S.length === 0);
  L.setItem("gamma", "three");
  S.setItem("xsess", "1");
  ck("own", L.getItem("gamma") === "three" && L.length === 1);
} else if (phase === "3") {
  ck("back", L.getItem("alpha") === "one" && L.getItem("beta") === "2" &&
     L.getItem("gamma") === null && L.length === 2);
  ck("sesskept", S.getItem("skey") === "sval" && S.getItem("tkey") === null);
} else if (phase === "4") {
  ck("newtab", L.getItem("alpha") === "one" && L.length === 2);
  ck("newsess", S.getItem("skey") === null && S.length === 0);
  S.setItem("tkey", "tval");
  ck("tset", S.getItem("tkey") === "tval");
} else if (phase === "2") {
  ck("persist", L.getItem("alpha") === "one" && L.getItem("beta") === "2" &&
     L.length === 2 && L.key(0) === "alpha" && L.key(1) === "beta");
  ck("sessgone", S.length === 0 && S.getItem("skey") === null);
} else if (phase === "y") {
  ck("persistx", L.getItem("gamma") === "three" && L.length === 1 &&
     L.getItem("alpha") === null);
  ck("sessgone", S.length === 0);
}
log("DONE");
</script>
</body>
</html>
"""

# IDB-S1: IndexedDB legs, phase via ?p= (1/x/3 on boot 1,
# 2/y on boot 2; two origins by port, as STORAGE-S1)
IDB = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>IDB Page</title>
</head>
<body>
<h1>IndexedDB</h1>
<p id="out">idb fixture</p>
<script>
var phase = (location.href.split("p=")[1] || "1").split("&")[0];
function log(s) { console.log("IDB" + phase + " " + s); }
function ck(name, cond) { log(name + "=" + (cond ? "ok" : "FAIL")); }
function reqP(r) {
  return new Promise(function (res, rej) {
    r.onsuccess = function () { res(r.result); };
    r.onerror = function () { rej(r.error); };
  });
}
function openP(name, ver) {
  return reqP(ver === undefined ? indexedDB.open(name)
                               : indexedDB.open(name, ver));
}
function done() {
  document.getElementById("out").textContent =
    "idb phase " + phase + " done";
  log("DONE");
}
function fail(e) {
  log("chain=FAIL " + (e && e.name) + " " + (e && e.message));
  done();
}
if (phase === "1") {
  ck("typeof", typeof indexedDB === "object" &&
     indexedDB instanceof IDBFactory);
  var ctorErr = "";
  try { IDBDatabase(); } catch (e) { ctorErr = e.name; }
  ck("ctor", ctorErr === "TypeError");
  ck("cmp", indexedDB.cmp(1, "a") < 0 &&
     indexedDB.cmp("a", [1]) < 0 &&
     indexedDB.cmp([1, 2], [1, 3]) < 0 &&
     indexedDB.cmp(2, 2) === 0 &&
     indexedDB.cmp(new Date(5), "a") < 0);
  var db = null, upgraded = "";
  reqP(indexedDB.deleteDatabase("lib"))
  .then(function () { return reqP(indexedDB.deleteDatabase("big")); })
  .then(function () {
    var r = indexedDB.open("lib", 1);
    r.onupgradeneeded = function (e) {
      upgraded = e.oldVersion + "->" + e.newVersion;
      var d = r.result;
      var books = d.createObjectStore("books",
                                      { keyPath: "id" });
      books.createIndex("byAuthor", "author");
      books.createIndex("byIsbn", "isbn", { unique: true });
      d.createObjectStore("kv", { autoIncrement: true });
      d.createObjectStore("notes");
    };
    return reqP(r);
  })
  .then(function (d) {
    db = d;
    ck("upgrade", upgraded === "0->1");
    ck("dbmeta", db.name === "lib" && db.version === 1 &&
       db.objectStoreNames.join(",") === "books,kv,notes");
    var tx = db.transaction("books", "readwrite");
    var st = tx.objectStore("books");
    ck("storemeta", st.name === "books" &&
       st.keyPath === "id" && st.autoIncrement === false &&
       st.indexNames.join(",") === "byAuthor,byIsbn");
    var keys = [];
    var p1 = reqP(st.put({ id: 1, title: "T1",
                           author: "ann", isbn: "A" }));
    var p2 = reqP(st.put({ id: 2, title: "T2",
                           author: "ann", isbn: "B" }));
    var p3 = reqP(st.put({ id: 3, title: "T3",
                           author: "bob", isbn: "C" }));
    var completed = new Promise(function (res) {
      tx.oncomplete = function () { res(true); };
    });
    return Promise.all([p1, p2, p3, completed])
      .then(function (v) {
        ck("putkeys", v[0] === 1 && v[1] === 2 &&
           v[2] === 3 && v[3] === true);
      });
  })
  .then(function () {
    var st = db.transaction("books").objectStore("books");
    return Promise.all([
      reqP(st.get(2)), reqP(st.get(99)),
      reqP(st.getAll(IDBKeyRange.bound(1, 2))),
      reqP(st.getAllKeys()), reqP(st.count()),
      reqP(st.count(IDBKeyRange.lowerBound(2))),
      reqP(st.index("byAuthor").get("ann")),
      reqP(st.index("byAuthor").getAll("ann")),
      reqP(st.index("byAuthor").count("bob")),
      reqP(st.index("byIsbn").getKey("B"))
    ]).then(function (v) {
      ck("get", v[0].title === "T2" && v[1] === undefined);
      ck("getall", v[2].length === 2 &&
         v[2][0].id === 1 && v[2][1].id === 2);
      ck("getallkeys", v[3].join(",") === "1,2,3");
      ck("count", v[4] === 3 && v[5] === 2);
      ck("indexget", v[6].id === 1 && v[7].length === 2 &&
         v[7][1].id === 2 && v[8] === 1 && v[9] === 2);
    });
  })
  .then(function () {
    /* constraint error + preventDefault keeps tx alive */
    return new Promise(function (res) {
      var tx = db.transaction("books", "readwrite");
      var st = tx.objectStore("books");
      var r1 = st.add({ id: 1, title: "dup",
                        author: "x", isbn: "Z" });
      var errName = "";
      r1.onerror = function (e) {
        errName = r1.error.name;
        e.preventDefault();
        var r2 = st.put({ id: 4, title: "T4",
                          author: "bob", isbn: "D" });
        r2.onsuccess = function () {
          var r3 = st.delete(4);
          r3.onsuccess = function () { res(errName); };
        };
      };
    }).then(function (errName) {
      ck("constraint", errName === "ConstraintError");
    });
  })
  .then(function () {
    /* unique index violation */
    return new Promise(function (res) {
      var tx = db.transaction("books", "readwrite");
      var st = tx.objectStore("books");
      var r = st.put({ id: 9, title: "T9", author: "x",
                       isbn: "A" });
      r.onerror = function (e) {
        e.preventDefault();
        res(r.error.name);
      };
      r.onsuccess = function () { res("no-error"); };
    }).then(function (n) {
      ck("unique", n === "ConstraintError");
    });
  })
  .then(function () {
    var tx = db.transaction(["kv", "notes"], "readwrite");
    var kv = tx.objectStore("kv");
    var notes = tx.objectStore("notes");
    return Promise.all([reqP(kv.put("a")), reqP(kv.put("b"))])
      .then(function (v) {
        ck("autoinc", v[0] === 1 && v[1] === 2);
        /* a fresh transaction per awaited step: reusing
           a drained transaction throws
           TransactionInactiveError, as in browsers */
        return reqP(db.transaction("kv").objectStore("kv")
                      .get(1));
      })
      .then(function (v) {
        ck("kvget", v === "a");
        function notes(mode) {
          return db.transaction("notes", mode)
                   .objectStore("notes");
        }
        return reqP(notes("readwrite").put({ t: "x" }, "k1"))
          .then(function () {
            return reqP(notes().get("k1"));
          })
          .then(function (v2) {
            ck("outline", v2.t === "x");
            return reqP(notes("readwrite").delete("k1"));
          })
          .then(function () {
            return reqP(notes().get("k1"));
          })
          .then(function (v3) {
            ck("delete", v3 === undefined);
            return reqP(notes("readwrite").put(1, "k2"));
          })
          .then(function () {
            return reqP(notes("readwrite").clear());
          })
          .then(function () {
            return reqP(notes().count());
          })
          .then(function (c) { ck("clear", c === 0); });
      });
  })
  .then(function () {
    var tx = db.transaction("kv", "readwrite");
    var kv = tx.objectStore("kv");
    var ab = new ArrayBuffer(3);
    new Uint8Array(ab).set([9, 8, 7]);
    return reqP(kv.put({
      d: new Date(1234567890), arr: [1, "x", null, true],
      u8: new Uint8Array([7, 8]), ab: ab,
      blob: new Blob(["hi"], { type: "text/plain" }),
      nested: { a: { b: 2 } }, u: undefined
    }, 100)).then(function () {
      return reqP(db.transaction("kv").objectStore("kv")
                    .get(100));
    }).then(function (v) {
      ck("roundtrip",
         v.d instanceof Date &&
         v.d.getTime() === 1234567890 &&
         v.arr.join(",") === "1,x,,true" &&
         v.u8 instanceof Uint8Array && v.u8[0] === 7 &&
         v.u8[1] === 8 &&
         v.ab instanceof ArrayBuffer &&
         new Uint8Array(v.ab)[2] === 7 &&
         v.blob instanceof Blob && v.blob.size === 2 &&
         v.blob.type === "text/plain" &&
         v.nested.a.b === 2 && "u" in v &&
         v.u === undefined);
    });
  })
  .then(function () {
    var e1 = "", e2 = "", e3 = "", e4 = "";
    var tx = db.transaction("books", "readwrite");
    try { tx.objectStore("books").put({ id: 5, f: function () {} }); }
    catch (e) { e1 = e.name; }
    try { tx.objectStore("books").put({ title: "nokey" }); }
    catch (e) { e2 = e.name; }
    tx.abort();
    var ro = db.transaction("books");
    try { ro.objectStore("books").put({ id: 5 }); }
    catch (e) { e3 = e.name; }
    try { ro.objectStore("books").get(NaN); }
    catch (e) { e4 = e.name; }
    ck("syncerrors", e1 === "DataCloneError" &&
       e2 === "DataError" && e3 === "ReadOnlyError" &&
       e4 === "DataError");
    /* abort rolls back an executed write */
    return new Promise(function (res) {
      var tx2 = db.transaction("books", "readwrite");
      var st = tx2.objectStore("books");
      var aborted = false;
      tx2.onabort = function () { aborted = true; };
      var r = st.put({ id: 50, title: "T50",
                       author: "z", isbn: "Y" });
      r.onsuccess = function () {
        tx2.abort();
        var st2 = db.transaction("books")
                    .objectStore("books");
        reqP(st2.get(50)).then(function (v) {
          ck("rollback", aborted && v === undefined);
          res();
        });
      };
    });
  })
  .then(function () {
    /* addEventListener delivery + inactive tx */
    return new Promise(function (res) {
      var tx = db.transaction("books");
      var st = tx.objectStore("books");
      var r = st.get(1);
      r.addEventListener("success", function (e) {
        var inactive = "";
        tx.oncomplete = function () {
          try { st.get(1); } catch (err) {
            inactive = err.name;
          }
          ck("listener", e.target.result.title === "T1" &&
             inactive === "TransactionInactiveError");
          res();
        };
      });
    });
  })
  .then(function () {
    /* host quota: third 3000-char value overflows the
       serialized-state cap and fails asynchronously */
    var big = "";
    for (var i = 0; i < 3000; i++) big += "x";
    var r = indexedDB.open("big", 1);
    r.onupgradeneeded = function () {
      r.result.createObjectStore("s");
    };
    return reqP(r).then(function (bdb) {
      function putBig(k) {
        var tx = bdb.transaction("s", "readwrite");
        return reqP(tx.objectStore("s").put(big, k));
      }
      return putBig("a").then(function () {
        return putBig("b");
      }).then(function () {
        return new Promise(function (res) {
          var tx = bdb.transaction("s", "readwrite");
          var rq = tx.objectStore("s").put(big, "c");
          rq.onerror = function () { res(rq.error.name); };
          rq.onsuccess = function () { res("no-error"); };
        });
      }).then(function (n) {
        ck("quota", n === "QuotaExceededError");
        var tx = bdb.transaction("s");
        return reqP(tx.objectStore("s").count());
      }).then(function (c) {
        ck("quota-keep", c === 2);
        bdb.close();
        return reqP(indexedDB.deleteDatabase("big"));
      });
    });
  })
  .then(function () {
    var tx = db.transaction("books", "readwrite");
    return reqP(tx.objectStore("books").delete(3))
      .then(function () {
        return reqP(db.transaction("books")
                      .objectStore("books").count());
      })
      .then(function (c) { ck("finalcount", c === 2); });
  })
  .then(function () {
    var sawUpgrade = false;
    var r = indexedDB.open("lib");
    r.onupgradeneeded = function () { sawUpgrade = true; };
    return reqP(r).then(function (d2) {
      ck("reopen", !sawUpgrade && d2.version === 1);
      d2.close();
      var e = "";
      try { d2.transaction("books"); } catch (err) {
        e = err.name;
      }
      ck("closed", e === "InvalidStateError");
    });
  })
  .then(done, fail);
} else if (phase === "x") {
  var sawUpgrade = false;
  var r = indexedDB.open("lib", 1);
  r.onupgradeneeded = function () {
    sawUpgrade = true;
    r.result.createObjectStore("books", { keyPath: "id" });
  };
  reqP(r).then(function (db) {
    var st = db.transaction("books", "readwrite")
               .objectStore("books");
    return reqP(st.count()).then(function (c) {
      ck("isolated", sawUpgrade && c === 0);
      return reqP(db.transaction("books", "readwrite")
                    .objectStore("books")
                    .put({ id: 7, title: "X7" }));
    }).then(function () {
      return reqP(db.transaction("books")
                    .objectStore("books").get(1));
    }).then(function (v) {
      ck("own", v === undefined);
    });
  }).then(done, fail);
} else if (phase === "3") {
  var sawUpgrade = false;
  var r = indexedDB.open("lib");
  r.onupgradeneeded = function () { sawUpgrade = true; };
  reqP(r).then(function (db) {
    var st = db.transaction("books").objectStore("books");
    return Promise.all([reqP(st.get(1)), reqP(st.get(7)),
                        reqP(st.count())])
      .then(function (v) {
        ck("back", !sawUpgrade && v[0].title === "T1" &&
           v[1] === undefined && v[2] === 2);
      });
  }).then(done, fail);
} else if (phase === "2") {
  var upgraded = "";
  var r = indexedDB.open("lib", 2);
  r.onupgradeneeded = function (e) {
    upgraded = e.oldVersion + "->" + e.newVersion;
    r.result.createObjectStore("extra", { keyPath: "id" });
  };
  reqP(r).then(function (db) {
    ck("upgrade2", upgraded === "1->2" && db.version === 2 &&
       db.objectStoreNames.join(",") ===
         "books,extra,kv,notes");
    var tx = db.transaction(["books", "kv", "extra"],
                            "readwrite");
    return Promise.all([
      reqP(tx.objectStore("books").get(1)),
      reqP(tx.objectStore("kv").get(2)),
      reqP(tx.objectStore("extra").put({ id: 1, v: "e" }))
    ]).then(function (v) {
      ck("persist", v[0].title === "T1" && v[1] === "b");
      db.close();
    });
  }).then(function () {
    return new Promise(function (res) {
      var r2 = indexedDB.open("lib", 1);
      r2.onerror = function () { res(r2.error.name); };
      r2.onsuccess = function () { res("no-error"); };
    });
  }).then(function (n) {
    ck("versionerror", n === "VersionError");
    var sawUpgrade = false;
    var r3 = indexedDB.open("lib", 2);
    r3.onupgradeneeded = function () { sawUpgrade = true; };
    return reqP(r3).then(function (db) {
      var st = db.transaction("extra").objectStore("extra");
      return reqP(st.get(1)).then(function (v) {
        ck("persist2", !sawUpgrade && v.v === "e");
      });
    });
  }).then(done, fail);
} else if (phase === "y") {
  openP("lib").then(function (db) {
    var st = db.transaction("books").objectStore("books");
    return Promise.all([reqP(st.get(7)), reqP(st.get(1))])
      .then(function (v) {
        ck("persistx", v[0].title === "X7" &&
           v[1] === undefined);
      });
  }).then(done, fail);
}
</script>
</body>
</html>
"""

# FETCH-S2: Request + streamed bodies + XHR
# progress; sequential legs against stream.test
# (proxy slow fixture), /hdecho, and the tls
# fixture /slowchunk (port via ?tls=). Self-counts
# ok/fail and logs the verdict line.
JSFETCH2 = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Fetch Streaming Test</title>
</head>
<body>
<h1>Fetch streaming</h1>
<p id="a">running</p>
<script>
var ok = 0, fail = 0;
function ck(name, cond, extra) {
  if (cond) { ok++; console.log("fetch2 ok " + name); }
  else {
    fail++;
    console.log("fetch2 FAIL " + name + " " +
                (extra === undefined ? "" : extra));
  }
}
function dec(u8) {
  var s = "", i;
  for (i = 0; i < u8.length; i++)
    s += String.fromCharCode(u8[i]);
  return s;
}
var tlsport = "8450";
(function () {
  var m = /tls=([0-9]+)/.exec(location.href);
  if (m) tlsport = m[1];
})();
var chain = Promise.resolve();
function step(fn) {
  chain = chain.then(fn).catch(function (e) {
    fail++;
    console.log("fetch2 FAIL step-throw " +
                (e && e.message ? e.message : e));
  });
}

/* leg 1: Request attributes, clone, consume rules */
step(function () {
  var req = new Request("hdecho", {
    method: "POST",
    headers: {"X-Req": "r1"},
    body: "req-body"
  });
  ck("req-method", req.method === "POST", req.method);
  ck("req-url", req.url.indexOf("hdecho") >= 0, req.url);
  ck("req-hdr", req.headers.get("x-req") === "r1");
  req.headers.set("X-Live", "live1");
  ck("req-hdr-live",
     req.headers.get("x-live") === "live1");
  ck("req-bodyused0", req.bodyUsed === false);
  ck("req-instanceof", req instanceof Request);
  var threw = false;
  try {
    new Request("hdecho", {method: "GET", body: "x"});
  } catch (e) { threw = true; }
  ck("req-get-body-throws", threw);
  var c = req.clone();
  return req.text().then(function (t) {
    ck("req-text", t === "req-body", t);
    ck("req-bodyused1", req.bodyUsed === true);
    return c.text();
  }).then(function (t) {
    ck("req-clone-text", t === "req-body", t);
    var threw2 = false;
    try { req.clone(); } catch (e) { threw2 = true; }
    ck("req-clone-disturbed-throws", threw2);
    return req.text().then(function () {
      ck("req-second-text-rejects", false);
    }, function () {
      ck("req-second-text-rejects", true);
    });
  });
});

/* leg 2: fetch(request) and init override */
step(function () {
  var req = new Request("hdecho", {
    method: "POST",
    headers: {"X-Req": "yes"},
    body: "via-request"
  });
  return fetch(req).then(function (r) {
    return r.text();
  }).then(function (t) {
    ck("fetch-req-echo",
       t.indexOf("method=POST") >= 0 &&
       t.indexOf("x-req=yes") >= 0 &&
       t.indexOf("body=via-request") >= 0,
       t.split(String.fromCharCode(10)).join(\"|\"));
    ck("fetch-req-disturbed", req.bodyUsed === true);
    return fetch(req).then(function () {
      ck("fetch-req-reuse-rejects", false);
    }, function () {
      ck("fetch-req-reuse-rejects", true);
    });
  }).then(function () {
    var r2 = new Request("hdecho", {
      method: "POST", body: "orig"
    });
    return fetch(r2, {method: "PUT",
                      body: "override"});
  }).then(function (r) { return r.text(); })
  .then(function (t) {
    ck("fetch-req-override",
       t.indexOf("method=PUT") >= 0 &&
       t.indexOf("body=override") >= 0,
       t.split(String.fromCharCode(10)).join(\"|\"));
  });
});

/* leg 3: chunked stream reader, arrival timing */
step(function () {
  var t0 = Date.now(), thead = 0;
  return fetch("http://stream.test/chunked")
  .then(function (r) {
    thead = Date.now() - t0;
    ck("stream-status", r.status === 200, r.status);
    ck("stream-hdr",
       r.headers.get("x-stream") === "slow",
       r.headers.get("x-stream"));
    ck("stream-body-obj",
       r.body instanceof ReadableStream);
    ck("stream-bodyused0", r.bodyUsed === false);
    var rd = r.body.getReader();
    ck("stream-locked", r.body.locked === true);
    ck("stream-bodyused1", r.bodyUsed === true);
    var threw = false;
    try { r.body.getReader(); } catch (e) {
      threw = true;
    }
    ck("stream-second-reader-throws", threw);
    var parts = [], times = [];
    function pump() {
      return rd.read().then(function (res) {
        if (res.done) return null;
        parts.push(dec(res.value));
        times.push(Date.now() - t0);
        return pump();
      });
    }
    return pump().then(function () {
      var all = parts.join("");
      ck("stream-content",
         all === "STREAM-ONE|STREAM-TWO|STREAM-THREE",
         all);
      ck("stream-chunks", parts.length >= 2,
         parts.length);
      var span = times[times.length - 1] - times[0];
      ck("stream-span", span >= 800, span);
      ck("stream-head-early",
         thead < times[times.length - 1] - 500,
         thead + "/" + times[times.length - 1]);
      console.log("fetch2 stream times head=" + thead +
                  " chunks=" + times.join(","));
      return r.text().then(function () {
        ck("stream-text-after-reader-rejects", false);
      }, function () {
        ck("stream-text-after-reader-rejects", true);
      });
    });
  });
});

/* leg 4: Content-Length stream + arrayBuffer */
step(function () {
  var t0 = Date.now();
  return fetch("http://stream.test/cl")
  .then(function (r) {
    var rd = r.body.getReader();
    var parts = [], times = [];
    function pump() {
      return rd.read().then(function (res) {
        if (res.done) return null;
        parts.push(dec(res.value));
        times.push(Date.now() - t0);
        return pump();
      });
    }
    return pump().then(function () {
      ck("cl-content",
         parts.join("") ===
           "STREAM-ONE|STREAM-TWO|STREAM-THREE",
         parts.join(""));
      ck("cl-span",
         times[times.length - 1] - times[0] >= 800,
         times.join(","));
    });
  }).then(function () {
    return fetch("http://stream.test/cl");
  }).then(function (r) { return r.arrayBuffer(); })
  .then(function (ab) {
    var u8 = new Uint8Array(ab);
    ck("arraybuffer",
       ab.byteLength === 34 && dec(u8).indexOf(
         "STREAM-ONE|") === 0,
       ab.byteLength);
  });
});

/* leg 5: cancel mid-stream */
step(function () {
  return fetch("http://stream.test/cancel")
  .then(function (r) {
    var rd = r.body.getReader();
    return rd.read().then(function (res) {
      ck("cancel-first",
         !res.done &&
           dec(res.value).indexOf("CANCEL") >= 0,
         res.done ? "done" : dec(res.value));
      return rd.cancel();
    }).then(function () {
      return rd.read();
    }).then(function (res) {
      ck("cancel-done", res.done === true);
    });
  });
});

/* leg 6: text() waits for the whole body; clone */
step(function () {
  var t0 = Date.now();
  return fetch("http://stream.test/chunked")
  .then(function (r) { return r.text(); })
  .then(function (t) {
    var dt = Date.now() - t0;
    ck("text-waits", dt >= 1100, dt);
    ck("text-content",
       t === "STREAM-ONE|STREAM-TWO|STREAM-THREE", t);
    return fetch("hdecho");
  }).then(function (r) {
    /* clone is completed-body only in this subset:
       let the small echo body finish landing first */
    return new Promise(function (res) {
      setTimeout(function () { res(r); }, 900);
    });
  }).then(function (r) {
    var c = r.clone();
    return r.text().then(function (t1) {
      return c.text().then(function (t2) {
        ck("resp-clone",
           t1 === t2 &&
             t1.indexOf("method=GET") >= 0,
           t1.split(String.fromCharCode(10)).join(\"|\"));
        var threw = false;
        try { r.clone(); } catch (e) { threw = true; }
        ck("resp-clone-disturbed-throws", threw);
      });
    });
  });
});

/* leg 7: XHR progress, chunked (no total) */
step(function () {
  return new Promise(function (resolve) {
    var x = new XMLHttpRequest();
    var ev = [], prog = [], rss = [];
    x.onreadystatechange = function () {
      rss.push(x.readyState);
    };
    x.onloadstart = function () { ev.push("start"); };
    x.onprogress = function (e) {
      ev.push("prog");
      prog.push(e.loaded + "/" + e.total + "/" +
                e.lengthComputable);
    };
    x.onload = function () { ev.push("load"); };
    x.onloadend = function () {
      ev.push("end");
      ck("xhr-chunked-status", x.status === 200,
         x.status);
      ck("xhr-chunked-text",
         x.responseText ===
           "STREAM-ONE|STREAM-TWO|STREAM-THREE",
         x.responseText);
      ck("xhr-chunked-prog-count", prog.length >= 2,
         prog.join(" "));
      var last = prog[prog.length - 1];
      ck("xhr-chunked-prog-final",
         last === "34/0/false", last);
      var mono = true, prev = -1, i;
      for (i = 0; i < prog.length; i++) {
        var ld = parseInt(prog[i], 10);
        if (ld < prev) mono = false;
        prev = ld;
      }
      ck("xhr-chunked-prog-mono", mono, prog.join(" "));
      ck("xhr-chunked-seq",
         ev[0] === "start" &&
           ev[ev.length - 2] === "load" &&
           ev[ev.length - 1] === "end",
         ev.join(","));
      ck("xhr-chunked-rs",
         rss.indexOf(2) >= 0 &&
           rss.indexOf(2) < rss.indexOf(3) &&
           rss.indexOf(3) < rss.indexOf(4),
         rss.join(","));
      console.log("fetch2 xhr-chunked ev=" +
                  ev.join(",") + " prog=" +
                  prog.join(" ") + " rs=" +
                  rss.join(","));
      resolve();
    };
    x.onerror = function () {
      ck("xhr-chunked-noerror", false);
      resolve();
    };
    x.open("GET", "http://stream.test/chunked");
    x.send();
  });
});

/* leg 8: XHR progress, Content-Length (total known) */
step(function () {
  return new Promise(function (resolve) {
    var x = new XMLHttpRequest();
    var prog = [], ev = [];
    x.onprogress = function (e) {
      prog.push(e.loaded + "/" + e.total + "/" +
                e.lengthComputable);
    };
    x.onload = function () { ev.push("load"); };
    x.onloadend = function () {
      ev.push("end");
      ck("xhr-cl-text",
         x.responseText ===
           "STREAM-ONE|STREAM-TWO|STREAM-THREE",
         x.responseText);
      ck("xhr-cl-prog-final",
         prog[prog.length - 1] === "34/34/true",
         prog.join(" "));
      ck("xhr-cl-seq",
         ev.join(",") === "load,end", ev.join(","));
      console.log("fetch2 xhr-cl prog=" +
                  prog.join(" "));
      resolve();
    };
    x.onerror = function () {
      ck("xhr-cl-noerror", false);
      resolve();
    };
    x.open("GET", "http://stream.test/cl");
    x.send();
  });
});

/* leg 9: XHR upload progress */
step(function () {
  return new Promise(function (resolve) {
    var x = new XMLHttpRequest();
    var body = "", i;
    for (i = 0; i < 600; i++) body += "u";
    var uev = [], uprog = [], xload = false;
    x.upload.onloadstart = function () {
      uev.push("start");
    };
    x.upload.onprogress = function (e) {
      uev.push("prog");
      uprog.push(e.loaded + "/" + e.total + "/" +
                 e.lengthComputable);
    };
    x.upload.onload = function () { uev.push("load"); };
    x.upload.onloadend = function () {
      uev.push("end");
    };
    x.onload = function () { xload = true; };
    x.onloadend = function () {
      ck("upload-seq",
         uev[0] === "start" &&
           uev.indexOf("load") >= 0 &&
           uev[uev.length - 1] === "end",
         uev.join(","));
      ck("upload-final",
         uprog[uprog.length - 1] === "600/600/true",
         uprog.join(" "));
      ck("upload-before-load", xload === true);
      ck("upload-echo",
         x.responseText.indexOf("method=POST") >= 0 &&
           x.responseText.length > 600,
         x.responseText.length);
      console.log("fetch2 upload ev=" + uev.join(",") +
                  " prog=" + uprog.join(" "));
      resolve();
    };
    x.onerror = function () {
      ck("upload-noerror", false);
      resolve();
    };
    x.open("POST", "hdecho");
    x.send(body);
  });
});

/* leg 10: https streamed body */
step(function () {
  var t0 = Date.now();
  return fetch("https://127.0.0.1:" + tlsport +
               "/slowchunk")
  .then(function (r) {
    ck("tls-stream-status", r.status === 200,
       r.status);
    var rd = r.body.getReader();
    var parts = [], times = [];
    function pump() {
      return rd.read().then(function (res) {
        if (res.done) return null;
        parts.push(dec(res.value));
        times.push(Date.now() - t0);
        return pump();
      });
    }
    return pump().then(function () {
      ck("tls-stream-content",
         parts.join("") ===
           "TLS-ONE|TLS-TWO|TLS-THREE",
         parts.join(""));
      ck("tls-stream-span",
         times[times.length - 1] - times[0] >= 800,
         times.join(","));
      console.log("fetch2 tls-stream times=" +
                  times.join(","));
    });
  });
});

chain.then(function () {
  document.getElementById("a").textContent =
    "fetch2 done ok=" + ok + " fail=" + fail;
  console.log("fetch2 done ok=" + ok + " fail=" + fail);
});
</script>
</body>
</html>
"""


CSS10 = """<!DOCTYPE html>
<html><head><title>Dynamic Pseudo Page</title><style>
#btn { background-color: #224466; color: #ffffff;
       padding: 24px; }
#btn:active { background-color: #cc2222; }
#btn:hover { color: #ffee00; }
#wrap { background-color: #223322; padding: 16px; }
#wrap:focus-within { background-color: #226622; }
#inp { border: 4px solid #445566;
       background-color: #182028; color: #ffffff; }
#inp:focus { border-color: #ff8800;
             background-color: #332211; }
.lab { display: block; background-color: #1a222c;
       color: #8899aa; padding: 12px; }
#cb:checked + .lab { background-color: #114422;
                      color: #00ff88; }
.rlab { display: block; background-color: #1a222c;
        color: #8899aa; padding: 12px; }
#rad:checked + .rlab { background-color: #441144;
                        color: #ff88ff; }
#dis:disabled { background-color: #555555;
                color: #999999; }
#en:enabled { background-color: #225522;
              color: #ffffff; }
#bb:disabled { background-color: #666666;
               color: #dddddd; }
body:active #plain { background-color: #662266; }
#plain { background-color: #222a33; color: #ffffff;
         padding: 24px; }
</style></head><body>
<div id="btn">PRESS TARGET</div>
<div id="wrap"><input id="inp" name="inp" type="text"
     value="focusme"></div>
<input id="cb" name="cb" type="checkbox"><span
     class="lab" id="lab">CHECK LABEL</span>
<input id="rad" name="rad" type="radio" checked><span
     class="rlab" id="rlab">RADIO LABEL</span>
<input id="dis" name="dis" type="text" value="off"
     disabled>
<input id="en" name="en" type="text" value="on">
<p><button id="bb" disabled>BUTTON OFF</button></p>
<div id="plain">PLAIN AREA</div>
<script>
var q = function(s) {
  return document.querySelectorAll(s).length; };
console.log("DYN checked=" + q(":checked"));
console.log("DYN disabled=" + q(":disabled"));
console.log("DYN enabled=" + q(":enabled"));
console.log("DYN hover=" + q(":hover"));
console.log("DYN focus=" + q(":focus"));
console.log("DYN active=" + q(":active"));
console.log("DYN nothover=" + q("div:not(:hover)"));
console.log("DYN DONE");
</script>
</body></html>
"""



# MEDIA-S1: <audio> element. tone.wav = 440 Hz, 3.0 s,
# 16 kHz stereo s16 (generated below); tone.mp3 =
# 660 Hz, 4.0 s, 44.1 kHz mono 64 kbps MPEG-1 Layer III
# (ffmpeg/libmp3lame, base64); bad.aac is AAC
# Main profile - the refused-format leg (AAC-S1:
# AAC-LC plays now, Main stays refused).
MEDIA = """<!DOCTYPE html>
<html><head><title>Media Page</title></head>
<body>
<h1>Audio Element</h1>
<p>WAV 440Hz</p>
<audio id="wav" src="tone.wav" controls></audio>
<p>MP3 660Hz</p>
<audio id="mp3" controls><source src="tone.mp3"></audio>
<p>AAC refused</p>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var wav = document.getElementById("wav");
var mp3 = document.getElementById("mp3");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
console.log("MEDIA init wavDur=" + f2(wav.duration) +
  " mp3Dur=" + f2(mp3.duration) +
  " ready=" + wav.readyState + "/" + mp3.readyState +
  " paused=" + wav.paused + " vol=" + wav.volume +
  " badReady=" + bad.readyState);
wav.addEventListener("loadedmetadata", function() {
  lm++; console.log("MEDIA lm wav dur=" + f2(wav.duration));
});
mp3.addEventListener("loadedmetadata", function() {
  lm++; console.log("MEDIA lm mp3 dur=" + f2(mp3.duration));
});
bad.addEventListener("error", function() {
  console.log("MEDIA bad error ready=" + bad.readyState);
});
wav.addEventListener("timeupdate", function() { tu++; });
wav.addEventListener("play", function() {
  console.log("MEDIA ev play paused=" + wav.paused);
});
wav.addEventListener("pause", function() {
  console.log("MEDIA ev pause ct=" + f2(wav.currentTime));
});
wav.addEventListener("ended", function() {
  console.log("MEDIA ev ended ct=" + f2(wav.currentTime) +
    " paused=" + wav.paused + " ended=" + wav.ended +
    " tu=" + tu);
  mp3.volume = 0.5;
  console.log("MEDIA vol set=" + mp3.volume);
  mp3.play().then(function() {
    console.log("MEDIA mp3 playing paused=" + mp3.paused);
  }, function(e) {
    console.log("MEDIA mp3 playerr " + e.name);
  });
  setTimeout(function() {
    console.log("MEDIA mp3 ct=" + f2(mp3.currentTime));
    mp3.pause();
    setTimeout(function() {
      console.log("MEDIA mp3 frozen ct=" +
        f2(mp3.currentTime) + " paused=" + mp3.paused);
      console.log("MEDIA DONE lm=" + lm);
    }, 600);
  }, 1100);
});
setTimeout(function() {
  console.log("MEDIA start lm=" + lm);
  wav.play().then(function() {
    console.log("MEDIA wav playing paused=" + wav.paused);
  }, function(e) {
    console.log("MEDIA wav playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = wav.currentTime;
    console.log("MEDIA wav ct1=" + f2(ct1));
    wav.pause();
    setTimeout(function() {
      console.log("MEDIA wav frozen ct=" +
        f2(wav.currentTime) + " d=" +
        f2(wav.currentTime - ct1));
      wav.currentTime = 2.6;
      console.log("MEDIA wav seek ct=" +
        f2(wav.currentTime));
      wav.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""


def _tone_wav():
    import math, struct
    rate, secs, freq = 16000, 3, 440
    frames = rate * secs
    data = bytearray()
    for i in range(frames):
        v = int(12000 * math.sin(2 * math.pi * freq * i / rate))
        data += struct.pack("<hh", v, v)
    hdr = b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE"
    hdr += b"fmt " + struct.pack("<IHHIIHH", 16, 1, 2, rate,
                                  rate * 4, 4, 16)
    hdr += b"data" + struct.pack("<I", len(data))
    return hdr + bytes(data)


TONE_WAV = _tone_wav()
import base64 as _b64
TONE_MP3 = _b64.b64decode("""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
8NgBzGyb/P05jjiULiRlZZ/mqm5NUGWm4CLgaGDwl/+aeKmRoI8xmUDRgwy9JZ1BX//xYzMADAgQ
FAAWAAsDiwSARCYL3f//6Y4sEIC0B6jaa7vRKLPr2U////xht4AcSP/7UsToA0scKwotf4RBPIVh
Qb/siJPxXpatmt+qb////7G7YPnAlvjpTEFNRTMuMTAwVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
TEFNRTMuMTAwVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVV//tSxPIAFCCVCDX3gAprGat3N7JDVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVX/+1LEoYPAAAGkHAAAIAAANIAAAARVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVQ==""")
# OPUS-S1: real Vorbis (was an OggS stub) - the
# refused-codec leg now proves codec refusal,
# not just a broken container. Defined below
# with the opus fixtures; placeholder replaced
# at route time via VORBIS_OGG.
TONE_OGG = None

SVG = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>SVG Page</title>
<style>
.clsfill { fill: #123456; }
.clsstroke { stroke: #654321; stroke-width: 5; fill: none; }
#byid { fill: #abcdef; }
svg .deep { fill: #0f0; }
</style>
</head>
<body>
<h1>Inline SVG S1</h1>
<p id="out">svg fixture</p>
<svg id="main" width="900" height="1100" viewBox="0 0 450 550">
<defs>
<linearGradient id="lg1" x1="0" y1="0" x2="1" y2="0">
<stop offset="0" stop-color="#ff0000"/>
<stop offset="1" stop-color="#0000ff"/>
</linearGradient>
<radialGradient id="rg1" cx="0.5" cy="0.5" r="0.5">
<stop offset="0%" stop-color="#ffffff"/>
<stop offset="100%" stop-color="#000000"/>
</radialGradient>
<linearGradient id="lguser" gradientUnits="userSpaceOnUse" x1="20" y1="0" x2="120" y2="0">
<stop offset="0" stop-color="#00ff00"/>
<stop offset="1" stop-color="#ff00ff"/>
</linearGradient>
<clipPath id="clipc"><circle cx="375" cy="475" r="30"/></clipPath>
<symbol id="sym1" viewBox="0 0 10 10">
<rect x="0" y="0" width="10" height="10" fill="#ff8000"/>
<rect x="2.5" y="2.5" width="5" height="5" fill="#004080"/>
</symbol>
<g id="star"><path d="M0,-18 L5,-6 L18,-6 L8,3 L11,16 L0,8 L-11,16 L-8,3 L-18,-6 L-5,-6 Z" fill="#ffd700" stroke="#b8860b" stroke-width="2"/></g>
</defs>
<rect x="0" y="0" width="450" height="550" fill="#ffffff"/>
<rect x="0" y="0" width="10" height="10" fill="#ff00ff"/>
<rect x="440" y="0" width="10" height="10" fill="#ff00ff"/>
<rect x="0" y="540" width="10" height="10" fill="#ff00ff"/>
<!-- row A: basic shapes -->
<rect x="20" y="15" width="50" height="50" fill="#ff0000"/>
<circle cx="115" cy="40" r="25" fill="#0000ff"/>
<ellipse cx="185" cy="40" rx="35" ry="20" fill="#008000"/>
<rect x="235" y="15" width="60" height="50" rx="15" fill="#ffa500"/>
<line x1="315" y1="60" x2="385" y2="15" stroke="#000000" stroke-width="6" stroke-linecap="round"/>
<!-- row B: chart -->
<rect x="20" y="120" width="30" height="40" fill="#4682b4"/>
<rect x="60" y="100" width="30" height="60" fill="#4682b4"/>
<rect x="100" y="135" width="30" height="25" fill="#4682b4"/>
<polyline points="20,155 75,95 115,130 160,90" fill="none" stroke="#800080" stroke-width="4"/>
<polygon points="200,160 240,95 280,160" fill="#008080"/>
<polygon points="310,160 350,95 390,160 350,135" fill="#dc143c" fill-rule="evenodd"/>
<!-- row C: paths -->
<path d="M45,235 C20,205 20,180 45,180 C70,180 70,205 45,235 Z" fill="#c71585"/>
<path d="M95,235 A30,30 0 1 1 155,235 A30,30 0 1 1 95,235 Z M110,235 A15,15 0 1 1 140,235 A15,15 0 1 1 110,235 Z" fill="#000080" fill-rule="evenodd"/>
<path d="M200,180 q25,55 50,0 t50,0" fill="none" stroke="#ff4500" stroke-width="5"/>
<path d="M330,180 h60 v40 h-60 Z M345,195 h30 v10 h-30 Z" fill="#2e8b57" fill-rule="evenodd"/>
<!-- row D: transforms -->
<g transform="translate(60,290) rotate(45)"><rect x="-25" y="-25" width="50" height="50" fill="#6a5acd"/></g>
<g transform="translate(150,265) scale(2,1)"><rect x="0" y="0" width="25" height="50" fill="#20b2aa"/></g>
<rect x="0" y="0" width="40" height="40" fill="#d2691e" transform="matrix(1,0,0.5,1,240,265)"/>
<use href="#star" transform="translate(370,290)"/>
<!-- row E: opacity -->
<rect x="20" y="330" width="60" height="50" fill="#ff0000"/>
<rect x="50" y="330" width="60" height="50" fill="#0000ff" fill-opacity="0.5"/>
<g opacity="0.5"><rect x="140" y="330" width="60" height="50" fill="#000000"/></g>
<rect x="230" y="330" width="60" height="50" fill="none" stroke="#ff0000" stroke-opacity="0.5" stroke-width="10"/>
<rect x="320" y="330" width="60" height="50" fill="#00ff00" opacity="0.25"/>
<!-- row F: gradients -->
<rect x="20" y="395" width="100" height="50" fill="url(#lg1)"/>
<rect x="140" y="395" width="80" height="50" fill="url(#rg1)"/>
<rect x="20" y="455" width="100" height="40" fill="url(#lguser)"/>
<rect x="140" y="455" width="80" height="40" fill="url(#missing) #123123"/>
<!-- row G: css + inheritance + use + clip -->
<rect class="clsfill" x="240" y="395" width="50" height="50"/>
<rect id="byid" x="310" y="395" width="50" height="50" fill="#ff0000"/>
<rect x="380" y="395" width="50" height="50" fill="#ff0000" style="fill:#00ced1"/>
<g fill="#8b4513"><rect x="240" y="455" width="40" height="40"/><circle cx="310" cy="475" r="20"/></g>
<use href="#sym1" x="140" y="505" width="50" height="40"/>
<rect x="330" y="430" width="90" height="90" fill="#4169e1" clip-path="url(#clipc)"/>
<g><rect class="deep" x="20" y="505" width="40" height="40"/></g>
<polyline class="clsstroke" points="80,545 110,510 140,545"/>
<!-- row H: text + dash + joins -->
<text x="210" y="535" font-size="28" fill="#000000">SVG OK</text>
<text x="390" y="535" font-size="20" text-anchor="middle" fill="#000080">MID</text>
<line x1="210" y1="505" x2="430" y2="505" stroke="#000000" stroke-width="4" stroke-dasharray="12 8"/>
</svg>
<svg id="plain" width="200" height="80">
<rect x="10" y="10" width="80" height="60" fill="#008b8b"/>
<circle cx="150" cy="40" r="30" fill="#9932cc"/>
</svg>
<svg id="meet" width="300" height="100" viewBox="0 0 100 100">
<rect x="0" y="0" width="100" height="100" fill="#b22222"/>
</svg>
<svg id="stretch" width="300" height="100" viewBox="0 0 100 100" preserveAspectRatio="none">
<rect x="0" y="0" width="100" height="100" fill="#228b22"/>
</svg>
<p>svg end</p>
<script>
function ck(name, cond) {
  console.log("SVG " + name + "=" + (cond ? "ok" : "FAIL"));
}
var m = document.getElementById("main");
ck("dom", !!m && m.tagName.toLowerCase() === "svg");
ck("children", document.querySelectorAll("#main rect").length > 10);
ck("qs", !!document.querySelector("#main .clsfill"));
ck("attr", m.getAttribute("viewBox") === "0 0 450 550" ||
   m.getAttribute("viewbox") === "0 0 450 550");
console.log("SVG DONE");
</script>
</body>
</html>
"""



# VIDEO-S1: <video> element. demo.webm = 320x240 VP8
# 15fps 4.0s (red|blue halves, white box moving right,
# green bottom strip from t=2) + Opus audio track
# (440 Hz; OPUS-S1 plays it, capture-asserted);
# poster.png = magenta|yellow;
# bad.mp4 = real H.264 MP4, the refused-format leg.
VIDEO = """<!DOCTYPE html>
<html><head><title>Video Page</title></head>
<body>
<h1>Video Element</h1>
<video id="v" src="demo.webm" poster="poster.png" controls></video>
<p>MP4 refused</p>
<video id="bad" src="bad.mp4" controls></video>
<script>
var v = document.getElementById("v");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
console.log("VIDEO init dur=" + f2(v.duration) +
  " vw=" + v.videoWidth + " vh=" + v.videoHeight +
  " ready=" + v.readyState + " paused=" + v.paused +
  " poster=" + v.poster +
  " badReady=" + bad.readyState);
v.addEventListener("loadedmetadata", function() {
  lm++; console.log("VIDEO lm dur=" + f2(v.duration));
});
bad.addEventListener("error", function() {
  console.log("VIDEO bad error ready=" + bad.readyState);
});
v.addEventListener("timeupdate", function() { tu++; });
v.addEventListener("play", function() {
  console.log("VIDEO ev play paused=" + v.paused);
});
v.addEventListener("pause", function() {
  console.log("VIDEO ev pause ct=" + f2(v.currentTime));
});
v.addEventListener("ended", function() {
  console.log("VIDEO ev ended ct=" + f2(v.currentTime) +
    " paused=" + v.paused + " ended=" + v.ended +
    " tu=" + tu);
  console.log("VIDEO DONE lm=" + lm);
});
setTimeout(function() {
  console.log("VIDEO start lm=" + lm);
  v.play().then(function() {
    console.log("VIDEO playing paused=" + v.paused);
  }, function(e) {
    console.log("VIDEO playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = v.currentTime;
    console.log("VIDEO ct1=" + f2(ct1));
    v.pause();
    setTimeout(function() {
      console.log("VIDEO frozen ct=" +
        f2(v.currentTime) + " d=" +
        f2(v.currentTime - ct1));
      v.currentTime = 3.0;
      console.log("VIDEO seek ct=" +
        f2(v.currentTime));
      v.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""
import base64 as _b64v
DEMO_WEBM = _b64v.b64decode("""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""")
POSTER_PNG = _b64v.b64decode("""iVBORw0KGgoAAAANSUhEUgAAAUAAAADwCAIAAAD+Tyo8AAAACXBIWXMAAAABAAAAAQBPJcTWAAAC
2UlEQVR4nO3TwQmAMADAwIruv3G1OwhSIncT5JPjHnPwX888dyfwoWt3APCegSHMwBBmYAgzMIQZ
GMIMDGEGhjADQ5iBIczAEGZgCDMwhBkYwgwMYQaGMANDmIEhzMAQZmAIMzCEGRjCDAxhBoYwA0OY
gSHMwBBmYAgzMIQZGMIMDGEGhjADQ5iBIczAEGZgCDMwhBkYwgwMYQaGMANDmIEhzMAQZmAIMzCE
GRjCDAxhBoYwA0OYgSHMwBBmYAgzMIQZGMIMDGEGhjADQ5iBIczAEGZgCDMwhBkYwgwMYQaGMAND
mIEhzMAQZmAIMzCEGRjCDAxhBoYwA0OYgSHMwBBmYAgzMIQZGMIMDGEGhjADQ5iBIczAEGZgCDMw
hBkYwgwMYQaGMANDmIEhzMAQZmAIMzCEGRjCDAxhBoYwA0OYgSHMwBBmYAgzMIQZGMIMDGEGhjAD
Q5iBIczAEGZgCDMwhBkYwgwMYQaGMANDmIEhzMAQZmAIMzCEGRjCDAxhBoYwA0OYgSHMwBBmYAgz
MIQZGMIMDGEGhjADQ5iBIczAEGZgCDMwhBkYwgwMYQaGMANDmIEhzMAQZmAIMzCEGRjCDAxhBoYw
A0OYgSHMwBBmYAgzMIQZGMIMDGEGhjADQ5iBIczAEGZgCDMwhBkYwgwMYQaGMANDmIEhzMAQZmAI
MzCEGRjCDAxhBoYwA0OYgSHMwBBmYAgzMIQZGMIMDGEGhjADQ5iBIczAEGZgCDMwhBkYwgwMYQaG
MANDmIEhzMAQZmAIMzCEGRjCDAxhBoYwA0OYgSHMwBBmYAgzMIQZGMIMDGEGhjADQ5iBIczAEGZg
CDMwhBkYwgwMYQaGMANDmIEhzMAQZmAIMzCEGRjCDAxhBoYwA0OYgSHMwBBmYAgzMIQZGMIMDGEG
hjADQ5iBIczAEGZgCDMwhBkYwgwMYQaGMANDmIEhzMAQZmAIMzCEGRjCDAxhC1QEB7iBRT/KAAAA
AElFTkSuQmCC""")
BAD_MP4 = _b64v.b64decode("""AAAAIGZ0eXBpc29tAAACAGlzb21pc28yYXZjMW1wNDEAAAAIZnJlZQAAA4FtZGF0AAACrgYF//+q
3EXpvebZSLeWLNgg2SPu73gyNjQgLSBjb3JlIDE2NCByMzEwOCAzMWUxOWY5IC0gSC4yNjQvTVBF
Ry00IEFWQyBjb2RlYyAtIENvcHlsZWZ0IDIwMDMtMjAyMyAtIGh0dHA6Ly93d3cudmlkZW9sYW4u
b3JnL3gyNjQuaHRtbCAtIG9wdGlvbnM6IGNhYmFjPTEgcmVmPTMgZGVibG9jaz0xOjA6MCBhbmFs
eXNlPTB4MzoweDExMyBtZT1oZXggc3VibWU9NyBwc3k9MSBwc3lfcmQ9MS4wMDowLjAwIG1peGVk
X3JlZj0xIG1lX3JhbmdlPTE2IGNocm9tYV9tZT0xIHRyZWxsaXM9MSA4eDhkY3Q9MSBjcW09MCBk
ZWFkem9uZT0yMSwxMSBmYXN0X3Bza2lwPTEgY2hyb21hX3FwX29mZnNldD0tMiB0aHJlYWRzPTQg
bG9va2FoZWFkX3RocmVhZHM9MSBzbGljZWRfdGhyZWFkcz0wIG5yPTAgZGVjaW1hdGU9MSBpbnRl
cmxhY2VkPTAgYmx1cmF5X2NvbXBhdD0wIGNvbnN0cmFpbmVkX2ludHJhPTAgYmZyYW1lcz0zIGJf
cHlyYW1pZD0yIGJfYWRhcHQ9MSBiX2JpYXM9MCBkaXJlY3Q9MSB3ZWlnaHRiPTEgb3Blbl9nb3A9
MCB3ZWlnaHRwPTIga2V5aW50PTI1MCBrZXlpbnRfbWluPTEwIHNjZW5lY3V0PTQwIGludHJhX3Jl
ZnJlc2g9MCByY19sb29rYWhlYWQ9NDAgcmM9Y3JmIG1idHJlZT0xIGNyZj0yMy4wIHFjb21wPTAu
NjAgcXBtaW49MCBxcG1heD02OSBxcHN0ZXA9NCBpcF9yYXRpbz0xLjQwIGFxPTE6MS4wMACAAAAA
N2WIhAAR//7n4/wKaysRxL9NUCjN6bXcqLo14dXGIU8gurtjqjfh3cMtTgUH12BEgAF7BrrBFMEA
AAAMQZokbEEP/qpVAB9wAAAACUGeQniHfwA9YQAAAAkBnmF0Q38AWUAAAAAJAZ5jakN/AFlBAAAA
EkGaaEmoQWiZTAh3//6plgB6wQAAAAtBnoZFESw7/wA9YQAAAAkBnqV0Q38AWUEAAAAJAZ6nakN/
AFlAAAAAEkGaqUmoQWyZTAhv//6nhADzgAAAA7Ntb292AAAAbG12aGQAAAAAAAAAAAAAAAAAAAPo
AAAD6AABAAABAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAEAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACAAAC3XRyYWsAAABcdGtoZAAAAAMAAAAAAAAAAAAA
AAEAAAAAAAAD6AAAAAAAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAA
AEAAAAAAoAAAAHgAAAAAACRlZHRzAAAAHGVsc3QAAAAAAAAAAQAAA+gAAAgAAAEAAAAAAlVtZGlh
AAAAIG1kaGQAAAAAAAAAAAAAAAAAACgAAAAoAFXEAAAAAAAtaGRscgAAAAAAAAAAdmlkZQAAAAAA
AAAAAAAAAFZpZGVvSGFuZGxlcgAAAAIAbWluZgAAABR2bWhkAAAAAQAAAAAAAAAAAAAAJGRpbmYA
AAAcZHJlZgAAAAAAAAABAAAADHVybCAAAAABAAABwHN0YmwAAADAc3RzZAAAAAAAAAABAAAAsGF2
YzEAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAAAoAB4AEgAAABIAAAAAAAAAAEVTGF2YzYyLjI4LjEw
MiBsaWJ4MjY0AAAAAAAAAAAAAAAY//8AAAA2YXZjQwFkAAr/4QAZZ2QACqzZQoR+XARAAAADAEAA
AAUDxIllgAEABmjr48siwP34+AAAAAAQcGFzcAAAAAEAAAABAAAAFGJ0cnQAAAAAAAAbyAAAAAAA
AAAYc3R0cwAAAAAAAAABAAAACgAABAAAAAAUc3RzcwAAAAAAAAABAAAAAQAAAGBjdHRzAAAAAAAA
AAoAAAABAAAIAAAAAAEAABQAAAAAAQAACAAAAAABAAAAAAAAAAEAAAQAAAAAAQAAFAAAAAABAAAI
AAAAAAEAAAAAAAAAAQAABAAAAAABAAAIAAAAABxzdHNjAAAAAAAAAAEAAAABAAAACgAAAAEAAAA8
c3RzegAAAAAAAAAAAAAACgAAAu0AAAAQAAAADQAAAA0AAAANAAAAFgAAAA8AAAANAAAADQAAABYA
AAAUc3RjbwAAAAAAAAABAAAAMAAAAGJ1ZHRhAAAAWm1ldGEAAAAAAAAAIWhkbHIAAAAAAAAAAG1k
aXJhcHBsAAAAAAAAAAAAAAAALWlsc3QAAAAlqXRvbwAAAB1kYXRhAAAAAQAAAABMYXZmNjIuMTIu
MTAy""")


# OPUS-S1: <audio> Ogg-Opus. celt.opus = 880 Hz 3.0 s
# CELT-only (config 31, 64k audio); silk.opus = 440 Hz
# SILK WB (config 9, voip 16k); hyb.opus = 660 Hz
# hybrid (config 15/31, voip 24k); bad.aac = AAC
# Main, the refused-codec leg (FLAC-S1: FLAC
# plays now). ffmpeg/libopus + flac, base64.
OPUS = """<!DOCTYPE html>
<html><head><title>Opus Page</title></head>
<body>
<h1>Opus Element</h1>
<audio id="celt" src="celt.opus" controls></audio>
<audio id="silk" controls><source src="silk.opus"></audio>
<audio id="hyb" src="hyb.opus" controls></audio>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var celt = document.getElementById("celt");
var silk = document.getElementById("silk");
var hyb = document.getElementById("hyb");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
console.log("OPUS init celtDur=" + f2(celt.duration) +
  " silkDur=" + f2(silk.duration) +
  " hybDur=" + f2(hyb.duration) +
  " ready=" + celt.readyState + "/" + silk.readyState +
  "/" + hyb.readyState +
  " paused=" + celt.paused +
  " badReady=" + bad.readyState);
celt.addEventListener("loadedmetadata", function() {
  lm++; console.log("OPUS lm celt dur=" + f2(celt.duration));
});
silk.addEventListener("loadedmetadata", function() {
  lm++; console.log("OPUS lm silk dur=" + f2(silk.duration));
});
hyb.addEventListener("loadedmetadata", function() {
  lm++; console.log("OPUS lm hyb dur=" + f2(hyb.duration));
});
bad.addEventListener("error", function() {
  console.log("OPUS bad error ready=" + bad.readyState);
});
celt.addEventListener("timeupdate", function() { tu++; });
celt.addEventListener("play", function() {
  console.log("OPUS ev play paused=" + celt.paused);
});
celt.addEventListener("ended", function() {
  console.log("OPUS ev ended ct=" + f2(celt.currentTime) +
    " paused=" + celt.paused + " ended=" + celt.ended +
    " tu=" + tu);
  silk.play().then(function() {
    console.log("OPUS silk playing paused=" + silk.paused);
  }, function(e) {
    console.log("OPUS silk playerr " + e.name);
  });
  setTimeout(function() {
    console.log("OPUS silk ct=" + f2(silk.currentTime));
    silk.pause();
    hyb.play().then(function() {
      console.log("OPUS hyb playing paused=" + hyb.paused);
    }, function(e) {
      console.log("OPUS hyb playerr " + e.name);
    });
    setTimeout(function() {
      console.log("OPUS hyb ct=" + f2(hyb.currentTime));
      hyb.pause();
      console.log("OPUS DONE lm=" + lm);
    }, 1200);
  }, 1200);
});
setTimeout(function() {
  console.log("OPUS start lm=" + lm);
  celt.play().then(function() {
    console.log("OPUS celt playing paused=" + celt.paused);
  }, function(e) {
    console.log("OPUS celt playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = celt.currentTime;
    console.log("OPUS celt ct1=" + f2(ct1));
    celt.pause();
    setTimeout(function() {
      console.log("OPUS celt frozen ct=" +
        f2(celt.currentTime) + " d=" +
        f2(celt.currentTime - ct1));
      celt.currentTime = 2.6;
      console.log("OPUS celt seek ct=" +
        f2(celt.currentTime));
      celt.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""
import base64 as _b64o
CELT_OPUS = _b64o.b64decode("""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
oDE1ZzOxygq9/ktqgDqUHcIM9miQdg==""")
SILK_OPUS = _b64o.b64decode("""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""")
HYB_OPUS = _b64o.b64decode("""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""")
VORBIS_OGG = _b64o.b64decode("""T2dnUwACAAAAAAAAAADwvPifAAAAAETl5YcBHgF2b3JiaXMAAAAAAYC7AAD/////APoAAP////+4
AU9nZ1MAAAAAAAAAAAAA8Lz4nwEAAACnDVFCDUD//////////////8kDdm9yYmlzDQAAAExhdmY2
Mi4xMi4xMDIBAAAAHwAAAGVuY29kZXI9TGF2YzYyLjI4LjEwMiBsaWJ2b3JiaXMBBXZvcmJpcx9C
Q1YBAAABABhjVClGmVLSSokZc5QxRplikkqJpYQWQkidcxRTqTnXnGusubUghBAaU1ApBZlSjlJp
GWOQKQWZUhBLSSV0EjonnWMQW0nB1phri0G2HIQNmlJMKcSUUopCCBlTjCnFlFJKQgcldA465hxT
jkooQbicc6u1lpZji6l0kkrnJGRMQkgphZJKB6VTTkJINZbWUikdc1JSakHoIIQQQrYghA2C0JBV
AAABAMBAEBqyCgBQAAAQiqEYigKEhqwCADIAAASgKI7iKI4jOZJjSRYQGrIKAAACABAAAMBwFEmR
FMmxJEvSLEvTRFFVfdU2VVX2dV3XdV3XdSA0ZBUAAAEAQEinmaUaIMIMZBgIDVkFACAAAABGKMIQ
A0JDVgEAAAEAAGIoOYgmtOZ8c46DZjloKsXmdHAi1eZJbirm5pxzzjknm3PGOOecc4pyZjFoJrTm
nHMSg2YpaCa05pxznsTmQWuqtOacc8Y5p4NxRhjnnHOatOZBajbW5pxzFrSmOWouxeaccyLl5klt
LtXmnHPOOeecc84555xzqhenc3BOOOecc6L25lpuQhfnnHM+Gad7c0I455xzzjnnnHPOOeecc4LQ
kFUAABAAAEEYNoZxpyBIn6OBGEWIacikB92jwyRoDHIKqUejo5FS6iCUVMZJKZ0gNGQVAAAIAAAh
hBRSSCGFFFJIIYUUUoghhhhiyCmnnIIKKqmkoooyyiyzzDLLLLPMMuuws8467DDEEEMMrbQSS021
1VhjrbnnnGsO0lpprbXWSimllFJKKQgNWQUAgAAAEAgZZJBBRiGFFFKIIaaccsopqKACQkNWAQCA
AAACAAAAPMlzREd0REd0REd0REd0RMdzPEeUREmUREm0TMvUTE8VVdWVXVvWZd32bWEXdt33dd/3
dePXhWFZlmVZlmVZlmVZlmVZlmVZgtCQVQAACAAAgBBCCCGFFFJIIaUYY8wx56CTUEIgNGQVAAAI
ACAAAADAURzFcSRHciTJkixJkzRLszzN0zxN9ERRFE3TVEVXdEXdtEXZlE3XdE3ZdFVZtV1Ztm3Z
1m1flm3f933f933f933f933f93UdCA1ZBQBIAADoSI6kSIqkSI7jOJIkAaEhqwAAGQAAAQAoiqM4
juNIkiRJlqRJnuVZomZqpmd6qqgCoSGrAABAAAABAAAAAAAomuIppuIpouI5oiNKomVaoqZqriib
suu6ruu6ruu6ruu6ruu6ruu6ruu6ruu6ruu6ruu6ruu6ruu6LhAasgoAkAAA0JEcyZEcSZEUSZEc
yQFCQ1YBADIAAAIAcAzHkBTJsSxL0zzN0zxN9ERP9ExPFV3RBUJDVgEAgAAAAgAAAAAAMCTDUixH
czRJlFRLtVRNtVRLFVVPVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVNU3TNE0gNGQl
AAAEAMBijcHlICElJeXeEMIQk54xJiG1XiEEkZLeMQYVg54yogxy3kLjEIMeCA1ZEQBEAQAAxiDH
EHPIOUepkxI556h0lBrnHKWOUmcpxZhizSiV2FKsjXOOUketo5RiLC12lFKNqcYCAAACHAAAAiyE
QkNWBABRAACEMUgppBRijDmnnEOMKeeYc4Yx5hxzjjnnoHRSKuecdE5KxBhzjjmnnHNSOieVc05K
J6EAAIAABwCAAAuh0JAVAUCcAIBBkjxP8jRRlDRPFEVTdF1RNF3X8jzV9ExTVT3RVFVTVW3ZVFVZ
ljzPND3TVFXPNFXVVFVZNlVVlkVV1W3TdXXbdFXdlm3b911bFnZRVW3dVF3bN1XX9l3Z9n1Z1nVj
8jxV9UzTdT3TdGXVdW1bdV1d90xTlk3XlWXTdW3blWVdd2XZ9zXTdF3TVWXZdF3ZdmVXt11Z9n3T
dYXflWVfV2VZGHZd94Vb15XldF3dV2VXN1ZZ9n1b14Xh1nVhmTxPVT3TdF3PNF1XdV1fV13X1jXT
lGXTdW3ZVF1ZdmXZ911X1nXPNGXZdF3bNl1Xll1Z9n1XlnXddF1fV2VZ+FVX9nVZ15Xh1m3hN13X
91VZ9oVXlnXh1nVhuXVdGD5V9X1TdoXhdGXf14XfWW5dOJbRdX1hlW3hWGVZOX7hWJbd95VldF1f
WG3ZGFZZFoZf+J3l9n3jeHVdGW7d58y67wzH76T7ytPVbWOZfd1ZZl93juEYOr/w46mqr5uuKwyn
LAu/7evGs/u+soyu6/uqLAu/KtvCseu+8/y+sCyj7PrCasvCsNq2Mdy+biy/cBzLa+vKMeu+UbZ1
fF94CsPzdHVdeWZdx/Z1dONHOH7KAACAAQcAgAATykChISsCgDgBAI8kiaJkWaIoWZYoiqbouqJo
uq6kaaapaZ5pWppnmqZpqrIpmq4saZppWp5mmpqnmaZomq5rmqasiqYpy6ZqyrJpmrLsurJtu65s
26JpyrJpmrJsmqYsu7Kr267s6rqkWaapeZ5pap5nmqZqyrJpmq6reZ5qep5oqp4oqqpqqqqtqqos
W55nmproqaYniqpqqqatmqoqy6aq2rJpqrZsqqptu6rs+rJt67ppqrJtqqYtm6pq267s6rIs27ov
aZppap5nmprnmaZpmrJsmqorW56nmp4oqqrmiaZqqqosm6aqypbnmaoniqrqiZ5rmqoqy6Zq2qpp
mrZsqqotm6Yqy65t+77ryrJuqqpsm6pq66ZqyrJsy77vyqruiqYpy6aq2rJpqrIt27Lvy7Ks+6Jp
yrJpqrJtqqouy7JtG7Ns+7pomrJtqqYtm6oq27It+7os27rvyq5vq6qs67It+7ru+q5w67owvLJs
+6qs+ror27pv6zLb9n1E05RlUzVt21RVWXZl2fZl2/Z90TRtW1VVWzZN1bZlWfZ9WbZtYTRN2TZV
VdZN1bRtWZZtYbZl4XZl2bdlW/Z115V1X9d949dl3ea6su3Lsq37qqv6tu77wnDrrvAKAAAYcAAA
CDChDBQashIAiAIAAIxhjDEIjVLOOQehUco55yBkzkEIIZXMOQghlJI5B6GUlDLnIJSSUgihlJRa
CyGUlFJrBQAAFDgAAATYoCmxOEChISsBgFQAAIPjWJbnmaJq2rJjSZ4niqqpqrbtSJbniaJpqqpt
W54niqapqq7r65rniaJpqqrr6rpomqapqq7ruroumqKpqqrrurKum6aqqq4ru7Ls66aqqqrryq4s
+8Kquq4ry7Jt68Kwqq7ryrJs27Zv3Lqu677v+8KRreu6LvzCMQxHAQDgCQ4AQAU2rI5wUjQWWGjI
SgAgAwCAMAYhgxBCBiGEkFJKIaWUEgAAMOAAABBgQhkoNGQlABADAAAQASGDEEIIIYQQQgghhBBC
CCGEEELnnHPOOeecc84JANiPcACQejAxMYWFhqwEAFIBAABjlFKKMecgRIw5xhh0EkqKGHOOMQel
pFQ5ByGEVFrLrXIOQggptVRb5pyU1mKMOcbMOSkpxVZzzqGU1GKsueaaOymt1ZprzbmW1mrNNedc
cy6txZprzjXn3HLMNeecc845xpxzzjnnnHMBADgNDgCgBzasjnBSNBZYaMhKACAVAIBARinGnHMO
OoQUY845ByGESCHGnHMOQggVY845Bx2EECrGHHMOQgghZM45ByGEEELInIMOOgghhNBBByGEEEIo
pXMQQgghhBJKCCGEEEIIIYQOQgghhBBCCCGEEEIIoZQSQgghhFBCKCUUAABY4AAAEGDD6ggnRWOB
hYasBACAAAAghyWolDNhkGPQY0OQctRMgxBTTnSmmJPaTMUUZA5EJ51EhlpQtpfMAgAAIAgACDAB
BAYICr4QAmIMAEAQIjNEQmEVLDAogwaHeQDwABEhEQAkJijSLi6gywAXdHHXgRCCEIQgFgdQQAIO
TrjhiTc84QYn6BSVOggAAAAAAAMAeAAAOCiAiIjmKiwuMDI0Njg6PAIAAAAAgAUAPgAAjg8gIqK5
CosLjAyNDY4OjwAAAAAAAAAAACAgIAAAAAAAEAAAACAgT2dnUwAAQL4AAAAAAADwvPifAgAAALZG
alsxHTcmJCcnJiUlJiYlJicmKCcmJyYmJigmJSUoJyYnJSYnJyUnJiYlKCcmJSgmJiclJnTl+2/v
+q8SmOSQFltsL74YH42PRqPRaDQajUYB+hi+DF4E8Oc+rid806KmeAYAGGMkAAAAAAAAAAAruN8S
kPYdZ4wKAADx+Cd/Th73qxOBWv3ULv4o3lpXAbg/u48J7yjyoaZ4UgAAAAAAAAAAAMQ2ACBUsGda
SgAA/ijeWlcBpD+7zwnv3A/UFE8KAAAAAAAAAAAAewBAhfLlIK0A/ijeWlcBuD+7zwnvKM5DTfGk
AAAAAAAAAAAAWG8AgIt2dAPNRwEAHim+qFcBpD+7jwnvKM6HmuJJAQAAAAAAAAAA0N8BILrsYsO6
eQAA/ijeWlcBuD+7zwnv+HegpnhSAAAAAAAAAAAArAkAkL3y5Xy9AgDeKD7tqwDSn93HhHdWH2qK
JwUAAAAAAAAAAEBMAQCECtY+tgoA/ijeWlcBuD+7zwnv+HegpnhSAAAAAAAAAAAA9AcAgEtg7VIP
AB4pvlhXAXQ+u982vKMs1BRPCgAAAAAAAAAAgPu/AcBFh6tObQIA/ijeWlcBuD+7zwnv+G9ATfGk
AAAAAAAAAAAA6JcBAJ8F64raAADeKD7tqwDSn93nhHdWDzXFkwIAAAAAAAAAACCbAIAKZdg1WQEA
/ijeWlcBuD+7zwnv+BuoKZ4UAAAAAAAAAAAA6wIAIFRw81FZAAAeKb6oVwGkP7uPCe8o9oea4kkB
AAAAAAAAAADQvwAgusTFqSMHAAAeKb6oVwGkP7uPCe/4T6CmeFIAAAAAAAAAAACsNwGA6KMrPjkB
AP4o3lpXAbg/u88J7yjGQ03xpAAAAIAAAAAAAEBsAwBCBbdGpgRABwDeKD7tqwDSn93HhHduBWqK
JwUAAAAEAAAAAADyAACgQrkeklaACQD+KN5aVwG4P7vPCe/4d6CmeFIAAAAAAAAAAACsYwBAtCOl
348CAB4pvqhXAaQ/u88J7yhuh5riSQEAAAAAAAAAANDfASC66OLokwMAAP4o3lpXAag/u48J7/hP
oKZ4UgAAAAAAAAAAAKyLAED2yv7DagAA3ig+7asA3J/da8I7iv2hpnhSAAAAAAAAAAAARAMAELJQ
U4uSAAD+KN5aVwG4P7vPCe/4B1BTPCkAAAAAAAAAAAD6IwDAJcoZYXsAAB4pvthXAXQ+u18b3lFO
1BRPCgAAAAgAAAAAANx/DQAuuuhGt2wCMAH+KN5aVwG4P7vPCe/4b0BN8aQAAAAAAAAAAADolwEA
lx1DHswDAN4oPu2rANKf3ceEd/wJ1BRPCgAAAAAAAAAAgJwGAFQop4cEFAD+KN5aVwGkP7vPCe/s
P9QUTwoAAAAAAAAAAIAYAwBCBf/3swoA/ijeWlcBuD+7zwnvKM6HmuJJAQAAAAEAAAAAgP4NAOAS
h3HOEgATAB4pvqhXAaQ/u48J7yjOh5riSQEAAAAAAAAAALBeAcBFH93Krm0AAP4o3lpXAbg/u88J
7/h3oKZ4UgAAAAAAAAAAAPSHAIDPgn/ftgoA3ig+rasA3J7d54B3Vh9qiicFAAAABAAAAAAAsgkA
qFBK/0krQAcA/ijeWlcBuD+7zwnv+BdQUzwpAAAAAAAAAAAA1jEAINowq6EMAB4pvthXAWw+u88N
7ygDNcWTAgAAAAAAAAAA4Pw/ABBddDFuHgAA/ijeWlcBuD+7zwnv+G9ATfGkAAAAgAAAAAAAwDoO
AESvzG6sATAB3ig+g6sAMp/drw3v9FFTPCkAAQCAAAAAAABAHAAAhAp2WAsEQAcA/ijeWlcBuD+7
zwnv+BuoKZ4UAAAAAAAAAAAA/REAoEL5/6avAP4o3lpXAbg/u88J7yjOQ03xpAAAAAAAAAAAAFgv
AOCiHV3rzi0AAB4pvqhXAaQ/u88J7yhuDzXFkwIAAAAAAAAAAKC/DQC47DDMnQcA/ijeWlcBuD+7
zwnvKNZDTfGkAAAAAAAAAAAAyAkAoEL5d/+AAgDeKD7tqwDSn93HhHduBWqKJwUAAAAAAAAAAEBM
AQCECs5YaxUA/ijeWlcBuD+7zwnv+HegpnhSAAAAQAAAAAAAoD8AAFziGHp/CYAOAB4pvlhXAWQ+
u18b3lFO1BRPCgAAAAAAAAAAgPt/AICLLrqJu00AAP4o3lpXAag/u48J7/hPoKZ4UgAAAAAAAAAA
APSHAIDPgtPh2gAA3ig+rasA1J7dx4B3FPtDTfGkAAAAAAAAAAAAyCYAoJJiEkZWAP4o3lpXAbg/
u88J7/gHUFM8KQAAACAAAAAAALAuAACJLdhvfRmADgAeKb6oVwGkP7vPCe8o9kNN8aQAAAAAAAAA
AADoXwAQXXRx4uEBAP4o3lpXAbg/u88J7yhuDzXFkwIAAAAAAAAAAGC9CQBEHwm9mwAA3ig+7asA
3J/dx4R3/AnUFE8KAAAACAAAAAAAxDYAIFRwIzQlACYA3ig+7asA0p/d54R3Vh9qiicFAAAAAAAA
AABAHgAAVCg3R6QVAP4o3lpXAbg/u88J7yj2h5riSQEAAAAAAAAAALDeAACiHTGcGgUAT2dnUwAE
AHcBAAAAAADwvPifAwAAAGXICdMvKCYlJSYmJScmJiUnJScmJSUnJiUlJicmJygmJCYkJycmJSUm
JiUmJyYoJyYndWseKb6oVwGkP7uPCe8ozoea4kkBAAAAAQAAAACA/g4A0UUXJw8PAOgA/ijeWlcB
qD+7jwnv+E+gpnhSAAAAAAAAAAAArIsAQLYqtx7WFADeKD7tqwDSn93HhHdWDzXFkwIAAAAAAAAA
ACBaAAChgqEXJAEA/ijeWlcBuD+7zwnv+BdQUzwpAAAAAAAAAAAA+gMAwCWwvrgHAB4pvthXAWw+
u18b3lEWaoonBQAAAAAAAAAAwP03ALjocNXuTQAA/ijeWlcBuD+7zwnv+G9ATfGkAAAAAAAAAAAA
6JcBAJc9Q+bnAQDeKD7tqwDSn93HhHf2H2qKJwUAAAAAAAAAAEBOAwAqlDVPAgoA/ijeWlcBuD+7
zwnv+BuoKZ4UAAAAEAAAAAAAWGMAQKjgswt1AuAB/ijeWlcBuD+7zwnvKM6HmuJJAQAAAAAAAAAA
0L8AILrERblxCQAeKb6oVwGkP7vPCe8oboea4kkBAAAAAAAAAACw3gQAoo9ucNYEAP4o3lpXAbg/
u88J7/gXUFM8KQAAAAAAAAAAAOwAAKGCzw5SAgDeKD7tqwDSn93HhHdWH2qKJwUAAAAEAAAAAADy
AACgQpkxPa0ADwD+KN5aVwG4P7vPCe/4d6CmeFIAAAAAAAAAAACsYwBAtKH05igAHim+WFcBdD67
3za8o+yoKZ4UAAAAAAAAAAAA5/8FgOiii+19BwAA/ijeWlcBqD+7jwnvKG4PNcWTAgAAAAAAAAAA
YF0EALJVmd1QAwDeKD6DqwA8n93nhneURE3xpAAEAAAAAAAAACCaAIBQQf1jgwAA/ijeWlcBuD+7
zwnv+BuoKZ4UAAAAAAAAAAAA/REA4BLlxe4eAB4pvqhXAaQ/u48J7yjWQ03xpAAAAAAAAAAAAFgv
AOCii27ZhU0AAP4o3lpXAbg/u88J7/hvQE3xpAAAAAAAAAAAAOiXAQCXHQX/zAMA3ig+7asA3J/d
x4R3/A3UFE8KAAAAAAAAAACAnAYAVChPLQYUAN4oPu2rANKf3ceEd24FaoonBQAAAAAAAAAAQEwB
AIQKnoWxCgD+KN5aVwG4P7vPCe8o9oea4kkBAAAAAAAAAADQvwEAXOIovrgEAB4pvqhXAaQ/u48J
7yjOh5riSQEAAAAAAAAAALBeAcBFF93K+U0AAP4o3lpXAag/u48J7/hPoKZ4UgAAAAAAAAAAAPSH
AIBPC57vaQMA3ig+rasA3J7d54B3FPlQUzwpAAAAIAAAAAAAkE0AQIUSsl5WgAUA/ijeWlcBuD+7
zwnv+BdQUzwpAAAAIAAAAAAAsI4BAIkt2GuhDMADAB4pvlhXAXQ+u18b3lEWaoonBQAAAAAAAAAA
wPm/BYDooou24Q4A/ije2lcBZD67jw3v+G9ATXE1wNu/1AAAAAAAAAAAFYr27gAA/ijeWlcBuD+7
jwnvKPKhpnhSAAAAAAAAAAAAxDYAIFSwZ1pKAAD+KN5aVwGkP7vPCe/cD9QUTwoAAAAAAAAAAAB7
AECF8uUgrQD+KN5aVwG4P7vPCe8ozkNN8aQAAAAAAAAAAABYbwCAi3Z0A81HAQAeKb6oVwGkP7uP
Ce8ozoea4kkBAAAAAAAAAADQ3wEguuxiw7p5AAD+KN5aVwG4P7vPCe/4d6CmeFIAAAAAAAAAAACs
CQCQvfLlfL0CAN4oPu2rANKf3ceEd1YfaoonBQAAAAAAAAAAQEwBAIQK1j62CgD+KN5aVwG4P7vP
Ce/4d6CmeFIAAAAAAAAAAAD0BwCAS2DtUg8AHim+WFcBdD673za8oyzUFE8KAAAAAAAAAACA+78B
wEWHq05tAgD+KN5aVwG4P7vPCe/4b0BN8aQAAAAAAAAAAADolwEAnwXritoAAN4oPu2rANKf3eeE
d1YPNcWTAgAAAAAAAAAAIJsAgApl2DVZAQD+KN5aVwG4P7vPCe/4G6gpnhQAAAAAAAAAAADrAgAg
VHDzUVkAAB4pvqhXAaQ/u48J7yj2h5riSQEAAAAAAAAAANC/ACC6xMWpIwcAAB4pvqhXAaQ/u48J
7/hPoKZ4UgAAAAAAAAAAAKw3AYDooys+OQEA/ijeWlcBuD+7zwnvKMZDTfGkAAAAgAAAAAAAQGwD
AEIFt0amBEAHAN4oPu2rANKf3ceEd24FaoonBQAAAAQAAAAAAPIAAKBCuR6SVoAJAP4o3lpXAbg/
u88J7/h3oKZ4UgAAAAAAAAAAAKxjAEC0I6XfjwIAHim+qFcBpD+7zwnvKG6HmuJJAQAAAAAAAAAA
0N8BILro4uiTAwAAHvm9Ddy43/v4+MI7j42a4lVvBu1fCqwkUQVAM3Je+5gRpqc9X7gW68165465
Y+7tpLJZ/2Lj76GyOZ1j4+8zlc3pSmz8PVa9OV15Yfw9Nv/L05W48feYvzld2Rx/j/nbScXUv+C2
AcPkFxPICQINAAUsFAAI3lf9sRbBH57j4wnf8FFTvORp0fk0xspdEgUAAFArnXf+9rnprnRsla++
SxevhZe3Y2fz2FmOOdl+o3JtsslqOXY3b3Kx8lo8dreWcrHyWjx2t5ZysZIUj92VKRcriandZbdb
knIAlAAEIAA=""")

# VORBIS-S1: <audio> Ogg-Vorbis. v1.ogg = 880 Hz 3.0 s
# 44.1 kHz stereo q5; v2.ogg = 440 Hz 3.0 s 22.05 kHz
# mono; v3.ogg = 660 Hz 3.0 s 48 kHz stereo;
# bad.aac = AAC Main, the refused-codec leg
# (FLAC-S1: FLAC plays now).
# ffmpeg/libvorbis + flac, base64.
VORBIS = """<!DOCTYPE html>
<html><head><title>Vorbis Page</title></head>
<body>
<h1>Vorbis Element</h1>
<audio id="va" src="v1.ogg" controls></audio>
<audio id="vb" controls><source src="v2.ogg"></audio>
<audio id="vc" src="v3.ogg" controls></audio>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var va = document.getElementById("va");
var vb = document.getElementById("vb");
var vc = document.getElementById("vc");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
console.log("VORBIS init vaDur=" + f2(va.duration) +
  " vbDur=" + f2(vb.duration) +
  " vcDur=" + f2(vc.duration) +
  " ready=" + va.readyState + "/" + vb.readyState +
  "/" + vc.readyState +
  " paused=" + va.paused +
  " badReady=" + bad.readyState);
va.addEventListener("loadedmetadata", function() {
  lm++; console.log("VORBIS lm va dur=" + f2(va.duration));
});
vb.addEventListener("loadedmetadata", function() {
  lm++; console.log("VORBIS lm vb dur=" + f2(vb.duration));
});
vc.addEventListener("loadedmetadata", function() {
  lm++; console.log("VORBIS lm vc dur=" + f2(vc.duration));
});
bad.addEventListener("error", function() {
  console.log("VORBIS bad error ready=" + bad.readyState);
});
va.addEventListener("timeupdate", function() { tu++; });
va.addEventListener("play", function() {
  console.log("VORBIS ev play paused=" + va.paused);
});
va.addEventListener("ended", function() {
  console.log("VORBIS ev ended ct=" + f2(va.currentTime) +
    " paused=" + va.paused + " ended=" + va.ended +
    " tu=" + tu);
  vb.play().then(function() {
    console.log("VORBIS vb playing paused=" + vb.paused);
  }, function(e) {
    console.log("VORBIS vb playerr " + e.name);
  });
  setTimeout(function() {
    console.log("VORBIS vb ct=" + f2(vb.currentTime));
    vb.pause();
    vc.play().then(function() {
      console.log("VORBIS vc playing paused=" + vc.paused);
    }, function(e) {
      console.log("VORBIS vc playerr " + e.name);
    });
    setTimeout(function() {
      console.log("VORBIS vc ct=" + f2(vc.currentTime));
      vc.pause();
      console.log("VORBIS DONE lm=" + lm);
    }, 900);
  }, 900);
});
setTimeout(function() {
  console.log("VORBIS start lm=" + lm);
  va.play().then(function() {
    console.log("VORBIS va playing paused=" + va.paused);
  }, function(e) {
    console.log("VORBIS playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = va.currentTime;
    console.log("VORBIS va ct1=" + f2(ct1));
    va.pause();
    setTimeout(function() {
      console.log("VORBIS va frozen ct=" +
        f2(va.currentTime) + " d=" +
        f2(va.currentTime - ct1));
      va.currentTime = 2.2;
      console.log("VORBIS va seek ct=" +
        f2(va.currentTime));
      va.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""

# VORBIS-S1: <video> WebM with a Vorbis audio track.
# vvid.webm = 320x240 VP8 15fps 3.0 s + Vorbis
# 550 Hz 44.1 kHz mono; bad.aac = AAC Main ADTS,
# the refused-codec leg. ffmpeg/libvpx+libvorbis+aac.
VORBIS_VIDEO = """<!DOCTYPE html>
<html><head><title>Vorbis Video Page</title></head>
<body>
<h1>Vorbis Video Element</h1>
<video id="v" src="vvid.webm" controls></video>
<p>AAC refused</p>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var v = document.getElementById("v");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
console.log("VVID init dur=" + f2(v.duration) +
  " vw=" + v.videoWidth + " vh=" + v.videoHeight +
  " ready=" + v.readyState + " paused=" + v.paused +
  " badReady=" + bad.readyState);
v.addEventListener("loadedmetadata", function() {
  lm++; console.log("VVID lm dur=" + f2(v.duration));
});
bad.addEventListener("error", function() {
  console.log("VVID bad error ready=" + bad.readyState);
});
v.addEventListener("timeupdate", function() { tu++; });
v.addEventListener("play", function() {
  console.log("VVID ev play paused=" + v.paused);
});
v.addEventListener("pause", function() {
  console.log("VVID ev pause ct=" + f2(v.currentTime));
});
v.addEventListener("ended", function() {
  console.log("VVID ev ended ct=" + f2(v.currentTime) +
    " paused=" + v.paused + " ended=" + v.ended +
    " tu=" + tu);
  console.log("VVID DONE lm=" + lm);
});
setTimeout(function() {
  console.log("VVID start lm=" + lm);
  v.play().then(function() {
    console.log("VVID playing paused=" + v.paused);
  }, function(e) {
    console.log("VVID playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = v.currentTime;
    console.log("VVID ct1=" + f2(ct1));
    v.pause();
    setTimeout(function() {
      console.log("VVID frozen ct=" +
        f2(v.currentTime) + " d=" +
        f2(v.currentTime - ct1));
      v.currentTime = 2.2;
      console.log("VVID seek ct=" +
        f2(v.currentTime));
      v.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""
import base64 as _b64vb
V1_OGG = _b64vb.b64decode("""T2dnUwACAAAAAAAAAAAHjA9jAAAAAC+TkW4BHgF2b3JiaXMAAAAAAkSsAAAAAAAAAHECAAAA
AAC4AU9nZ1MAAAAAAAAAAAAAB4wPYwEAAADKbYxCEkD/////////////////////kQN2b3Ji
aXMNAAAATGF2ZjYyLjEyLjEwMgEAAAAfAAAAZW5jb2Rlcj1MYXZjNjIuMjguMTAyIGxpYnZv
cmJpcwEFdm9yYmlzKUJDVgEACAAAADFMIMWA0JBVAAAQAABgJCkOk2ZJKaWUoSh5mJRISSml
lMUwiZiUicUYY4wxxhhjjDHGGGOMIDRkFQAABACAKAmOo+ZJas45ZxgnjnKgOWlOOKcgB4pR
4DkJwvUmY26mtKZrbs4pJQgNWQUAAAIAQEghhRRSSCGFFGKIIYYYYoghhxxyyCGnnHIKKqig
ggoyyCCDTDLppJNOOumoo4466ii00EILLbTSSkwx1VZjrr0GXXxzzjnnnHPOOeecc84JQkNW
AQAgAAAEQgYZZBBCCCGFFFKIKaaYcgoyyIDQkFUAACAAgAAAAABHkRRJsRTLsRzN0SRP8ixR
EzXRM0VTVE1VVVVVdV1XdmXXdnXXdn1ZmIVbuH1ZuIVb2IVd94VhGIZhGIZhGIZh+H3f933f
930gNGQVACABAKAjOZbjKaIiGqLiOaIDhIasAgBkAAAEACAJkiIpkqNJpmZqrmmbtmirtm3L
sizLsgyEhqwCAAABAAQAAAAAAKBpmqZpmqZpmqZpmqZpmqZpmqZpmmZZlmVZlmVZlmVZlmVZ
lmVZlmVZlmVZlmVZlmVZlmVZlmVZlmVZQGjIKgBAAgBAx3Ecx3EkRVIkx3IsBwgNWQUAyAAA
CABAUizFcjRHczTHczzHczxHdETJlEzN9EwPCA1ZBQAAAgAIAAAAAABAMRzFcRzJ0SRPUi3T
cjVXcz3Xc03XdV1XVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVYHQkFUAAAQA
ACGdZpZqgAgzkGEgNGQVAIAAAAAYoQhDDAgNWQUAAAQAAIih5CCa0JrzzTkOmuWgqRSb08GJ
VJsnuamYm3POOeecbM4Z45xzzinKmcWgmdCac85JDJqloJnQmnPOeRKbB62p0ppzzhnnnA7G
GWGcc85p0poHqdlYm3POWdCa5qi5FJtzzomUmye1uVSbc84555xzzjnnnHPOqV6czsE54Zxz
zonam2u5CV2cc875ZJzuzQnhnHPOOeecc84555xzzglCQ1YBAEAAAARh2BjGnYIgfY4GYhQh
piGTHnSPDpOgMcgppB6NjkZKqYNQUhknpXSC0JBVAAAgAACEEFJIIYUUUkghhRRSSCGGGGKI
IaeccgoqqKSSiirKKLPMMssss8wyy6zDzjrrsMMQQwwxtNJKLDXVVmONteaec645SGultdZa
K6WUUkoppSA0ZBUAAAIAQCBkkEEGGYUUUkghhphyyimnoIIKCA1ZBQAAAgAIAAAA8CTPER3R
ER3RER3RER3RER3P8RxREiVREiXRMi1TMz1VVFVXdm1Zl3Xbt4Vd2HXf133f141fF4ZlWZZl
WZZlWZZlWZZlWZZlCUJDVgEAIAAAAEIIIYQUUkghhZRijDHHnINOQgmB0JBVAAAgAIAAAAAA
R3EUx5EcyZEkS7IkTdIszfI0T/M00RNFUTRNUxVd0RV10xZlUzZd0zVl01Vl1XZl2bZlW7d9
WbZ93/d93/d93/d93/d939d1IDRkFQAgAQCgIzmSIimSIjmO40iSBISGrAIAZAAABACgKI7i
OI4jSZIkWZImeZZniZqpmZ7pqaIKhIasAgAAAQAEAAAAAACgaIqnmIqniIrniI4oiZZpiZqq
uaJsyq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7rukBoyCoAQAIAQEdyJEdy
JEVSJEVyJAcIDVkFAMgAAAgAwDEcQ1Ikx7IsTfM0T/M00RM90TM9VXRFFwgNWQUAAAIACAAA
AAAAwJAMS7EczdEkUVIt1VI11VItVVQ9VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVV1TRN0zSB0JCVAAAZAADkpKbUeg4SYpA5iUFoCEnEHMVcOumco1yMh5AjRkntIVPMEAS1
mNBJhRTU4lpqHXNUi42tZEhBLbbGUiHlqAdCQ1YIAKEZAA7HARxNAxxLAwAAAAAAAABJ0wBN
FAHNEwEAAAAAAADA0TRAEz1AE0UAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABxNAzRRBDRRBAAAAAAAAABNFAHR
VAHRNAEAAAAAAABAE0XAM0VANFUAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABxNAzRRBDRRBAAAAAAAAABNFAFR
NQFPNAEAAAAAAABAE0VANE1AVE0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABAAABDgAAARZCoSEr
AoA4AQCH40CSIEnwNIBjWfA8eBpME+BYFjwPmgfTBAAAAAAAAAAAAEDyNHgePA+mCZA0D54H
z4NpAgAAAAAAAAAAACB5HjwPngfTBEieB8+D58E0AQAAAAAAAAAAAPBME6YJ0YRqAjzThGnC
NGGqAAAAAAAAAAAAAAAAAAAAAAAAAAAAAIAAAIABBwCAABPKQKEhKwKAOAEAh6NIEgAAOJJk
WQAAoEiSZQEAgGVZngcAAJJleR4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAgAAAgAEHAIAAE8pAoSErAYAoAACHolgW
cBzLAo5jWUCSLAtgWQBNA3gaQBQBgAAAgAIHAIAAGzQlFgcoNGQlABAFAOBwFMvSNFHkOJal
aaLIcSxL00SRZWmapokiNEvTRBGe53mmCc/zPNOEKIqiaQJRNE0BAAAFDgAAATZoSiwOUGjI
SgAgJADA4TiW5XmiKIqmaZqqynEsy/NEURRNU1Vdl+NYlueJoiiapqq6LsvSNM8TRVE0TVV1
XWia54miKJqmqrouNE0UTdM0VVVVXRea5ommaZqqqqquC88TRdM0TVV1XdcFomiapqmqruu6
QBRN0zRV1XVdF4iiaJqmqrqu6wLTNE1VVV3XlWWAaaqqqrquLANUVVVd15VlGaCqquq6rivL
ANd1XdmVZVkG4LquK8uyLAAA4MABACDACDrJqLIIG0248AAUGrIiAIgCAACMYUoxpQxjEkIK
oWFMQkghZFJSKimlCkIqJZVSQUilpFIySi2lllIFIZWSSqkgpFJSKQUAgB04AIAdWAiFhqwE
APIAAAhjlGLMOeckQkox5pxzEiGlGHPOOakUY84555yUkjHnnHNOSsmYc845J6VkzDnnnJNS
Oueccw5KKaV0zjnnpJRSQuicc1JKKZ1zzjkBAEAFDgAAATaKbE4wElRoyEoAIBUAwOA4lqVp
nieKpmlJkqZ5nieapmlqkqRpnieKpmmaPM/zRFEUTVNVeZ7niaIomqaqcl1RFE3TNE1VJcui
KIqmqaqqCtM0TdNUVVWFaZqmaaqq68K2VVVVXdd1Yduqqqqu67rAdV3XdWUZuK7ruq4sCwAA
T3AAACqwYXWEk6KxwEJDVgIAGQAAhDEIKYQQUgYhpBBCSCmFkAAAgAEHAIAAE8pAoSErAYBw
AACAEIwxxhhjjDE2jGGMMcYYY4wxcQpjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYYY4wxxhhj
jDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYY
Y4wxxhhjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcbYWmuttVYAGM6FA0BZhI0zrCSdFY4GFxqy
EgAICQAAjEGIMegklJJKShVCjDkoJZWWWoqtQogxCKWk1FpsMRbPOQehpJRaiim24jnnpKTU
WowxxlpcCyGllFqLLbYYm2whpJRSazHGWmMzSrWUWosxxhhrLEq5lFJrscUYa41FKJtbazHG
WmutNSnlc0ux1VpjrLUmo4ySMcZaa6y11iKUUjLGFFOstdaahDDG9xhjrDHnWpMSwvgeUy2x
1VprUkopI2SNqcZac05KCWWMjS3VlHPOBQBAPTgAQCUYQScZVRZhowkXHoBCQ1YCALkBAAhC
SjHGmHPOOeeccw5SpBhzzDnnIIQQQgghpAgxxphzzkEIIYQQQkgZY8w55yCEEEIIoYSSUsqY
c85BCCGEUkopJaXUOecghBBCKKWUUkpKqXPOQQghhFJKKaWUlFIIIYQQQgillFJKKSmllEII
IYQSSimllFJSSimFEEIIpZRSSimlpJRSCiGEEEoppZRSSkkppRRCCaWUUkoppZSSUkoppRBK
KaWUUkopJaWUUkqllFJKKaWUUkpKKaWUSimllFJKKaWUlFJKKZVSSimllFJKKSmllFJKqZRS
SimllFJSSimllFIppZRSSimlpJRSSimlUkoppZRSSkkppZRSSqWUUkoppZSSUkoppZRSKqWU
UkoppQAAoAMHAIAAIyotxE4zrjwCRxQyTECFhqwEAMgAABAHsbTWWquMcspJSa1DRhrmoKTY
SQchtVhLZSBByklKnYIIKQaphYwqpZiTlkLLmFIMYisxdIwxRznlVELHGAAAAIIAAAMRMhMI
FECBgQwAOEBIkAIACgsMHcNFQEAuIaPAoHBMOCedNgAAQYjMEImIxSAxoRooKqYDgMUFhnwA
yNDYSLu4gC4DXNDFXQdCCEIQglgcQAEJODjhhife8IQbnKBTVOpAAAAAAAAeAOABACDZACIi
opnj6PD4AAkRGSEpMTlBEQAAAAAAOwD4AABIUoCIiGjmODo8PkBCREZISkxOUAIAAAEEAAAA
AEAAAQgICAAAAAAABAAAAAgIT2dnUwAAQK4AAAAAAAAHjA9jAgAAACws8MAtOGRFREZIQ0ZH
R0RGR0VCREVFR0JGQkdGR0RHR0ZCRElFRENHQkZGRUVDSEZCfFHRW/7JAH6BsP6iorf8kwH8
AmF9QCFU6oAxxhgAMSqImvSO9+mnn3766aeffurz+Xw+n8/n8ylaR03uy/9QKX/hB1NqqKMm
9+V/qJS/8IMpNRza7Xa73eYJkZFFvfVGBgAAAACAACABAAAAQMRqY2tna6NqsbW3sVqssdao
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
R63PL3+DUWrDXEcG7FHr88vfYJTaMNeRAYR5TAAAAABAAgABQAIAAAAAkNoVABhBRUGLDrRw
wIIDlivEJ4QFARwwAAq+R63PL3+DEZaGvRoZsEetzy9/gxGWhr0aGUCYxwQAAAAAJAAQACQA
AAAAAKFtBQDBiFXRWKcoZsFQlnCFpQlTDgMKGOAABL5Hra8vf4NRuoK9jlzYo9bXl7/BKF3B
XkcuEOYxAQAAAAAJAAQACQAAAABARmsTAIvYoqiqolFVhWFZwrBi0oQliSglABxwAAa+R63P
L3+DUXLBXkcu7FHr88vfYJRcsNeRC4R5TAAAAABAAgAAEgAAAAAA2WgJQDAiqjWiVTWipRzC
Uo4YTxKQIBSAAQi+R63PL3+DUXLB3EYO7FHr88vfYJRcMLeRA4R5TAAAAAAAkAABAAAAAAAA
hLYkYASjoEUHOtGACw64IFwGUiAAMDAAvketzy9/gxFyw15HLuxR6/PL32CE3LDXkQuEeUwA
AAAAAAAgAEgAAAAAAGRtCQCMoIrGWkVjLeFQlnBEOaIMJCgFAAEMvketzy9/gxFqwV5HLuxR
6/PL32CEWrDXkQuEeUwAAAAAAAAgAEgAAAAAACJatAKA2KKoqqJoVUVhWYahrKQkI0FFCQHg
AAK+R63PL3+DEdaGvRppsEetzy9/gxHWhr0aaUCYxwQAAAAAAAACgAQAAAAAILVVADCCrYjW
OkQ1A0oZwhGVRgmHBQGggAC+R62vL3+DUbqGvY4M2KPW15e/wShdw15HBhDmMQEAAAAAAIAA
AAAAAAAAoe0BGMEoaNGgEw1cMOCCYQWlUcKAAga+R63PL3+DUfqGvY0s2KPW55e/wSh9w95G
FhDmMQEAAAAAAIAAIAEAAAAASG2aABixRbFW0VgVhrKEoQISwmJEkAUACBCeRy39W0SgED4H
ca6jb53Jo5b+LSJQCJ+DONfRt87s4nYAABIAABIAAQFAAgAAAAAgGw0AAMOaDdasWYhaWrfR
RuuWalizyRY2WTPUqnWrliwIw3CERIQZiPEI6N9ISWgKQMEAHIABvqZs9NPPgFD6J3bY6Lew
pmz008+AUPondtjot7A73UGMmZmZiR0ciJmZCQAAAADE0ha2tMm6IVZtsNkmG62YasVGm2y2
waphWLVmozWrBqYV6zZYNcSqDba0yUYrlobGdevv7k6u23LfXY2rdL3rJN/m1U4i5365W/Vz
Z+tlrnO/3E39LFvv8zr37W46v2Srfp7cd+am88vduv88ue/P69wvd6t+7mx9Z27mfmVu7muV
fJupdzVy9molZ++rEjlTuxpXmVerbDo/d3KmflUi9ytz0/l5tu4z17lf7qbzc2erfp7ct7vW
z2y9z5t8Bg==""")
V2_OGG = _b64vb.b64decode("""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
hBBCKaWk1FprIYQQSimlpJRaizGEEEIppaSSUmsxllJKSSmllFJrLcZSSikppZRSS63FmFJK
KaXWWmstxhhTSiml1FprscUYY2qttdZaizHGGGtNrbXWWosxxhhjrQUAABw4AAAEGEEnGVUW
YaMJFx6AQkNWBABRAACAMYgxxBhyjkHIoETOMQmZhMg5R6WTkkkJoZXWMimhlZJa5JyT0lHK
qJSWQmmZpNJaaKEAALADBwCwAwuh0JCVAEAeAACBkFKMOeccUooxxpxzDimlGGPOOacYY8w5
55xTjDHmnHPOMcacc8455xhjzjnnnHPOOeeccw5C55xzzjkHoXPOOecghNA555xzEEIoAACo
wAEAIMBGkc0JRoIKDVkJAKQCAADIMOacc1JSapRiDEIIpaTUKMUYhBBKSSlzDkIIpaTUWsYY
dBJKSam1DkIopaTUWowdhBJKSam1GDsIpaSUUmsxdhBKSaml1mIspaTUWmsx1lpKSam11mKs
NaXUWowx1lprSqm1GGOstdYCAMATHACACmxYHeGkaCyw0JCVAEAGAMAQAMABAAADDgAAASaU
gUJDVgIAqQAAgDGMOecchFIapZyDEEIpqTRKOQchhFJSypyTUEopKbWWOSellFJSaq2DUEpK
KbUWYwehlJRSai3GDkIqKbUWY40dhFJSai3GGEMpKbUWY4y1hlJSai3GGGstKbUWY4215lpS
ai3GGmvNtQAAhAYHALADG1ZHOCkaCyw0ZCUAkAcAQCDEGGOMOYeUYowx55xDSjHGmHPOMcYY
c8455xhjjDnnnHOMMeecc845xphzzjnnHHPOOeecc44555xzzjnnnHPOOeecc84555xzzgkA
ACpwAAAIsFFkc4KRoEJDVgIA4QAAgDGMOccYdBJSapiCDkIIJaTQQqOYcxBCKKWk1DLopKRU
SkqtxZY5J6WkUlJKrcUOQkoppdRajDF2EFJKKaXWYoy1g1BKSi3FWGOtHYRSUmqttRhrDaWk
1FpsMdaacyglpdZajLHWmktKrcVYY6255lxSai22WGutNefUWowx1pprzr2n1mKMsdaac+69
AACTBwcAqAQbZ1hJOiscDS40ZCUAkBsAgCDEmHPOQQghhBBCCCFSijHnIIQQQgghlFJKpBRj
zkEIIYQQQgghhIwx56CDEEIIpZRSSikZY85BCCGEEEoopYQSOueggxBCCaWUUkoppXTOOQgh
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
31+/fg3r1KlT8cvXr+2cODURX3OcyELBiQgA""")
V3_OGG = _b64vb.b64decode("""T2dnUwACAAAAAAAAAAAUxmArAAAAAEGPKUABHgF2b3JiaXMAAAAAAoC7AAAAAAAAAHECAAAA
AAC4AU9nZ1MAAAAAAAAAAAAAFMZgKwEAAAAPX0/lEkD/////////////////////kQN2b3Ji
aXMNAAAATGF2ZjYyLjEyLjEwMgEAAAAfAAAAZW5jb2Rlcj1MYXZjNjIuMjguMTAyIGxpYnZv
cmJpcwEFdm9yYmlzKUJDVgEACAAAADFMIMWA0JBVAAAQAABgJCkOk2ZJKaWUoSh5mJRISSml
lMUwiZiUicUYY4wxxhhjjDHGGGOMIDRkFQAABACAKAmOo+ZJas45ZxgnjnKgOWlOOKcgB4pR
4DkJwvUmY26mtKZrbs4pJQgNWQUAAAIAQEghhRRSSCGFFGKIIYYYYoghhxxyyCGnnHIKKqig
ggoyyCCDTDLppJNOOumoo4466ii00EILLbTSSkwx1VZjrr0GXXxzzjnnnHPOOeecc84JQkNW
AQAgAAAEQgYZZBBCCCGFFFKIKaaYcgoyyIDQkFUAACAAgAAAAABHkRRJsRTLsRzN0SRP8ixR
EzXRM0VTVE1VVVVVdV1XdmXXdnXXdn1ZmIVbuH1ZuIVb2IVd94VhGIZhGIZhGIZh+H3f933f
930gNGQVACABAKAjOZbjKaIiGqLiOaIDhIasAgBkAAAEACAJkiIpkqNJpmZqrmmbtmirtm3L
sizLsgyEhqwCAAABAAQAAAAAAKBpmqZpmqZpmqZpmqZpmqZpmqZpmmZZlmVZlmVZlmVZlmVZ
lmVZlmVZlmVZlmVZlmVZlmVZlmVZlmVZQGjIKgBAAgBAx3Ecx3EkRVIkx3IsBwgNWQUAyAAA
CABAUizFcjRHczTHczzHczxHdETJlEzN9EwPCA1ZBQAAAgAIAAAAAABAMRzFcRzJ0SRPUi3T
cjVXcz3Xc03XdV1XVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVYHQkFUAAAQA
ACGdZpZqgAgzkGEgNGQVAIAAAAAYoQhDDAgNWQUAAAQAAIih5CCa0JrzzTkOmuWgqRSb08GJ
VJsnuamYm3POOeecbM4Z45xzzinKmcWgmdCac85JDJqloJnQmnPOeRKbB62p0ppzzhnnnA7G
GWGcc85p0poHqdlYm3POWdCa5qi5FJtzzomUmye1uVSbc84555xzzjnnnHPOqV6czsE54Zxz
zonam2u5CV2cc875ZJzuzQnhnHPOOeecc84555xzzglCQ1YBAEAAAARh2BjGnYIgfY4GYhQh
piGTHnSPDpOgMcgppB6NjkZKqYNQUhknpXSC0JBVAAAgAACEEFJIIYUUUkghhRRSSCGGGGKI
IaeccgoqqKSSiirKKLPMMssss8wyy6zDzjrrsMMQQwwxtNJKLDXVVmONteaec645SGultdZa
K6WUUkoppSA0ZBUAAAIAQCBkkEEGGYUUUkghhphyyimnoIIKCA1ZBQAAAgAIAAAA8CTPER3R
ER3RER3RER3RER3P8RxREiVREiXRMi1TMz1VVFVXdm1Zl3Xbt4Vd2HXf133f141fF4ZlWZZl
WZZlWZZlWZZlWZZlCUJDVgEAIAAAAEIIIYQUUkghhZRijDHHnINOQgmB0JBVAAAgAIAAAAAA
R3EUx5EcyZEkS7IkTdIszfI0T/M00RNFUTRNUxVd0RV10xZlUzZd0zVl01Vl1XZl2bZlW7d9
WbZ93/d93/d93/d93/d939d1IDRkFQAgAQCgIzmSIimSIjmO40iSBISGrAIAZAAABACgKI7i
OI4jSZIkWZImeZZniZqpmZ7pqaIKhIasAgAAAQAEAAAAAACgaIqnmIqniIrniI4oiZZpiZqq
uaJsyq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7ruq7rukBoyCoAQAIAQEdyJEdy
JEVSJEVyJAcIDVkFAMgAAAgAwDEcQ1Ikx7IsTfM0T/M00RM90TM9VXRFFwgNWQUAAAIACAAA
AAAAwJAMS7EczdEkUVIt1VI11VItVVQ9VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVV1TRN0zSB0JCVAAAZAADkpKbUeg4SYpA5iUFoCEnEHMVcOumco1yMh5AjRkntIVPMEAS1
mNBJhRTU4lpqHXNUi42tZEhBLbbGUiHlqAdCQ1YIAKEZAA7HARxNAxxLAwAAAAAAAABJ0wBN
FAHNEwEAAAAAAADA0TRAEz1AE0UAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABxNAzRRBDRRBAAAAAAAAABNFAHR
VAHRNAEAAAAAAABAE0XAM0VANFUAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABxNAzRRBDRRBAAAAAAAAABNFAFR
NQFPNAEAAAAAAABAE0VANE1AVE0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABAAABDgAAARZCoSEr
AoA4AQCH40CSIEnwNIBjWfA8eBpME+BYFjwPmgfTBAAAAAAAAAAAAEDyNHgePA+mCZA0D54H
z4NpAgAAAAAAAAAAACB5HjwPngfTBEieB8+D58E0AQAAAAAAAAAAAPBME6YJ0YRqAjzThGnC
NGGqAAAAAAAAAAAAAAAAAAAAAAAAAAAAAIAAAIABBwCAABPKQKEhKwKAOAEAh6NIEgAAOJJk
WQAAoEiSZQEAgGVZngcAAJJleR4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAgAAAgAEHAIAAE8pAoSErAYAoAACHolgW
cBzLAo5jWUCSLAtgWQBNA3gaQBQBgAAAgAIHAIAAGzQlFgcoNGQlABAFAOBwFMvSNFHkOJal
aaLIcSxL00SRZWmapokiNEvTRBGe53mmCc/zPNOEKIqiaQJRNE0BAAAFDgAAATZoSiwOUGjI
SgAgJADA4TiW5XmiKIqmaZqqynEsy/NEURRNU1Vdl+NYlueJoiiapqq6LsvSNM8TRVE0TVV1
XWia54miKJqmqrouNE0UTdM0VVVVXRea5ommaZqqqqquC88TRdM0TVV1XdcFomiapqmqruu6
QBRN0zRV1XVdF4iiaJqmqrqu6wLTNE1VVV3XlWWAaaqqqrquLANUVVVd15VlGaCqquq6rivL
ANd1XdmVZVkG4LquK8uyLAAA4MABACDACDrJqLIIG0248AAUGrIiAIgCAACMYUoxpQxjEkIK
oWFMQkghZFJSKimlCkIqJZVSQUilpFIySi2lllIFIZWSSqkgpFJSKQUAgB04AIAdWAiFhqwE
APIAAAhjlGLMOeckQkox5pxzEiGlGHPOOakUY84555yUkjHnnHNOSsmYc845J6VkzDnnnJNS
Oueccw5KKaV0zjnnpJRSQuicc1JKKZ1zzjkBAEAFDgAAATaKbE4wElRoyEoAIBUAwOA4lqVp
nieKpmlJkqZ5nieapmlqkqRpnieKpmmaPM/zRFEUTVNVeZ7niaIomqaqcl1RFE3TNE1VJcui
KIqmqaqqCtM0TdNUVVWFaZqmaaqq68K2VVVVXdd1Yduqqqqu67rAdV3XdWUZuK7ruq4sCwAA
T3AAACqwYXWEk6KxwEJDVgIAGQAAhDEIKYQQUgYhpBBCSCmFkAAAgAEHAIAAE8pAoSErAYBw
AACAEIwxxhhjjDE2jGGMMcYYY4wxcQpjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYYY4wxxhhj
jDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcYY
Y4wxxhhjjDHGGGOMMcYYY4wxxhhjjDHGGGOMMcbYWmuttVYAGM6FA0BZhI0zrCSdFY4GFxqy
EgAICQAAjEGIMegklJJKShVCjDkoJZWWWoqtQogxCKWk1FpsMRbPOQehpJRaiim24jnnpKTU
WowxxlpcCyGllFqLLbYYm2whpJRSazHGWmMzSrWUWosxxhhrLEq5lFJrscUYa41FKJtbazHG
WmutNSnlc0ux1VpjrLUmo4ySMcZaa6y11iKUUjLGFFOstdaahDDG9xhjrDHnWpMSwvgeUy2x
1VprUkopI2SNqcZac05KCWWMjS3VlHPOBQBAPTgAQCUYQScZVRZhowkXHoBCQ1YCALkBAAhC
SjHGmHPOOeeccw5SpBhzzDnnIIQQQgghpAgxxphzzkEIIYQQQkgZY8w55yCEEEIIoYSSUsqY
c85BCCGEUkopJaXUOecghBBCKKWUUkpKqXPOQQghhFJKKaWUlFIIIYQQQgillFJKKSmllEII
IYQSSimllFJSSimFEEIIpZRSSimlpJRSCiGEEEoppZRSSkkppRRCCaWUUkoppZSSUkoppRBK
KaWUUkopJaWUUkqllFJKKaWUUkpKKaWUSimllFJKKaWUlFJKKZVSSimllFJKKSmllFJKqZRS
SimllFJSSimllFIppZRSSimlpJRSSimlUkoppZRSSkkppZRSSqWUUkoppZSSUkoppZRSKqWU
UkoppQAAoAMHAIAAIyotxE4zrjwCRxQyTECFhqwEAMgAABAHsbTWWquMcspJSa1DRhrmoKTY
SQchtVhLZSBByklKnYIIKQaphYwqpZiTlkLLmFIMYisxdIwxRznlVELHGAAAAIIAAAMRMhMI
FECBgQwAOEBIkAIACgsMHcNFQEAuIaPAoHBMOCedNgAAQYjMEImIxSAxoRooKqYDgMUFhnwA
yNDYSLu4gC4DXNDFXQdCCEIQglgcQAEJODjhhife8IQbnKBTVOpAAAAAAAAcAOABACDZACIi
opnj6PD4AAkRGSEpMTlBEQAAAAAANgD4AABIUoCIiGjmODo8PkBCREZISkxOUAIAAAEEAAAA
AEAAAQgICAAAAAAABAAAAAgIT2dnUwAAQL4AAAAAAAAUxmArAgAAACkK4YMxL2pJTUtOT05G
T0xOTUpKTU9OTUpLTEtPS05MSU1LTk9ORk9MTk1KSk1PTk1KS0xLT2RiL1+eZQaClom9fHmW
GQjaAVTrBjDGGACsFVB7/scej8fj46effvrph099flUAOmetAx8CyNSdB85bhNQU56x14EMA
mbrzwHmLkJriM7Ko1qlbp7amtlKtlAAAKQAAgCQBAhAAAAAAQI1YAatqDNYGQGqNQJo0CXER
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""")
BAD_FLAC = _b64vb.b64decode("""ZkxhQwAAACISABIAAALyAATwCsRA8AAArESkhLZg2eAzsJvtnmhqdHPsBAAALg0AAABMYXZm
NjIuMTIuMTAyAQAAABUAAABlbmNvZGVyPUxhdmY2Mi4xMi4xMDKBACAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAD/+FkIADxOAAABAAH/Av0D+ATuBeAGzOaoIRXt
8hO912QfRB/3xDMADCSeQzJJJPDMzmQmhnNJmSTTMnznJPJ55DPJyeScknmTkyaQyTmTnMzM
meZMyZ8k3DJ8k5kzDMzkh5D5MhpMmfJJeZck/J85mSeSc5SENJk4ZkmSTJMzTJJw5DlCcmUy
bMzzPkpOTyZM5PJJyTmTOSTnOTJmZzlJNJM8mSkzmTOSZDmSZSGZTJmSHyTOTMkknMkzPM5P
n5J85M8znkySZJzMyTJOYTJkmSckpzJmnNyczmSfJJOkJk5kmYTOczmeTmSTOZDMnkmcmTks
mcycnmfMkzkJ2QyTyTMyHknQnmZJPMkzmfksyczzmZyTyGTkmTJMzJDLJnPh5M85meZmTwzJ
OScySZ5kmkkk8JPJJmckkk2SZkzNOeZNknzJPTJJmZnMPOZJzJJPDmfOTOSHcJPJnPJkpDky
ZySeQlkhsJzJkzMknnJMnyTzmSZycyXDpDOTkkshnMzOQych8hM5DJOTDJyZJPOfOSeZJnJy
mTmSZTJkJmSSeSZMychnMJyT8kmZyTOcnM8mTMpOcM8nJmGZmcmc4SkzMPzmZk3kyTznJOTk
pk88yZmSckkmmSZyTLMnJQzD+Q/lmczM+SSWSSkkzmGZkmTIZ5JLhzOZh/JmkmcycmZZh+ZK
SZOTJk5zOTJpPJnJOZzOmTPJkk+ZzmTk5DJzPJmZySTJJnMz4fkPJmSWSZ85zMzPJ5k2ZJMk
mSTJk8kmcwnychmhmZkmczM5PlMmkkk9CTJyTSTnmTJMOSmSZyF5J8mc0knyZmScpmcmSwkn
kMySSTwzM5kJoZzSZkk0zJ85yTyeeQzycnknJJ5k5MmkMk5k5zMzJnmTMmfJNwyfJOZMwzM5
IeQ+TIaTJnySXmXJPyfOZknknOUhDSZOGZJkkyTM0yScOQ5QnJlMmzM8z5KTk8mTOTySck5k
zkk5zkyZmc5STSTPJkpM5kzkmQ5kmUhmUyZkh8kzkzJJJzJMzzOT5+SfOTPM55MkmSczMkyT
mEyZJknJKcyZpzcnM5knySTpCZOZJmEznM5nk5kkzmQzJ5JnJk5LJnMnJ5nzJM5CdkMk8kzM
h5J0J5mSTzJM5n5LMnM85mck8hk5JkyTMyQyyZz4eTPOZnmZk8MyTknMkmeZJpJJPCTySZnJ
JJNkmZMzTnmTZJ8yT0ySZmZzDzmScySTw5nzkzkh3CTyZzyZKQ5MmcknkJZIbCcyZMzJJ5yT
J8k85kmcnMlw6Qzk5JLIZzMzkMnIfITOQyTkwycmSTznzknmSZycpk5kmUyZCZkknkmTMnIZ
zCck/JJmckznJzPJkzKTnDPJyZhmZnJnOEpMzD85mZN5Mk85yTk5KZPPMmZknJJJpkmckyzJ
yUMw/kP5ZnMzPkklkkpJM5hmZJkyGeSS4czmYfyZpJnMnJmWYfmSkmTkyZOczkyaTyZyTmcz
pkzyZJPmc5k5OQyczyZmckkySZzM+H5DyZklkmfOczMzyeZNmSTJJkkyZPJJnMJ8nIZoZmZJ
nMzOT5TJpJJPQkyck0k55kyTDkpkmcheSfJnNJJ8mZknKZnJksJJ5DMkkk8MzOZCaGc0mZJN
MyfOck8nnkM8nJ5JySeZOTJpDJOZOczMyZ5kzJnyTcMmtKv/+FkIATtO/Yz+i/+LAIwBjAKL
A4cEf+aobRUz8c+672xPU1/RxEAABkzDMzmHkPkyGkyZzJJeZZJPyfOZknknOUhDSZOGZJyT
JMzTJJw5DlCcmUyeZnmcyUnJ5Mmc+STknMmcknOcmTMznMk0kzyZMmcyZyTIcyTKQzKZMyQ/
JnJmSSTmSZJ5nJ8/JPnJnmc8mTyTmZkmScwmTJMk5JTmTNObk5nMk+SSdITJzkzCZzmczycy
SZzIZk8kzkknJSTOZOTzPmSZyE7IZJ5JmZDyehPMySeZJkzPycyczzmZyTyZOTkyTMyQyyZz
4eTPOYZ5mZPDMk5JzJJnmSaSSbhnkkzOSSSbJMyZmmTzJsk+ZJ6ZJMzM5h5zJPkknhzPnJnJ
D8JPJnPJkpDkyGcknkNkmwnMmTMySeckyfJPOZJnJzJmHkM5OSSyGczM5DJyHyEzwyTkwycm
STznzknmSZycpJOZJlMmQnnJ5JzMnIZzCck5ySZnJM5yczyZMyk5wzycmYZmZyZzhKTMw8zm
Zk/JknnOScnJTJ55kzMk5JJ0yTOSZZk5KGYfyH8szmZnySSyTSSZzDMyTJkM8klw5nMw/kzS
TOZOTJLMPzJSTJyZMnOZyZNJ5M5JzOZ0yZ5MknMznMnJyGSzPJmZySckmczPh+Q8mZJZJnzn
MyTPJ5k2ckySczJk8kmcwnychmhmZkmczM5PlMmkkk9CTJyTSTnnMzDkpkmcheSeSZzSSfJm
ZJymZyZLJJ5DMySTwzM5kJoZzkzJJpmT5zkk5PDyGeTk8k5JPMnJk0hknMnOZmZMPMmZM+Sb
hk+ScyZhmZzDyHyZDSZM5kkvMskn5PnMyTyTnKQhpMnDMk5JkmZpkk4chyhOTKZPMzzOZKTk
8mTOfJJyTmTOSTnOTJmZzmSaSZ5MmTOZM5JkOZJlIZlMmZIfkzkzJJJzJMk8zk+fknzkzzOe
TJ5JzMyTJOYTJkmSckpzJmnNyczmSfJJOkJk5yZhM5zOZ5OZJM5kMyeSZySTkpJnMnJ5nzJM
5CdkMk8kzMh5PQnmZJPMkyZn5OZOZ5zM5J5MnJyZJmZIZZM58PJnnMM8zMnhmSck5kkzzJNJ
JNwzySZnJJJNkmZMzTJ5k2SfMk9MkmZmcw85knySTw5nzkzkh+EnkznkyUhyZDOSTyGyTYTm
TJmZJPOSZPknnMkzk5kzDyGcnJJZDOZmchk5D5CZ4ZJyYZOTJJ5z5yTzJM5OUknMkymTITzk
8k5mTkM5hOSc5JMzkmc5OZ5MmZSc4Z5OTMMzM5M5wlJmYeZzMyfkyTznJOTkpk88yZmSckk6
ZJnJMsyclDMP5D+WZzMz5JJZJpJM5hmZJkyGeSS4czmYfyZpJnMnJklmH5kpJk5MmTnM5Mmk
8mck5nM6ZM8mSTmZzmTk5DJZnkzM5JOSTOZnw/IeTMkskz5zmZJnk8ybOSZJOZkyeSTOYT5O
QzQzMyTOZmcnymTSSSehJk5JpJzzmZhyUyTOQvJPJM5pJPkzMk5TM5Mlkk8hmZJJ4ZmcyE0M
5yZkk0zJ85yScnh5DPJyeScknmTkyaQyTmTnMzMmHmTMmfJNwyfJOZMwzM5h5D5MhpMmcySX
mWST8nzmZJ5JzlIQ0mThmSckyTM0yScOQ5QnJlMnmZ5nMlJycFxY//hZCAIyTvsn/B79Gf4W
/xYAFwEXAhfmqPMU6e9nsmd533I/04P5gBnySck5kzknnOcmZnOZJpJnkyZM5kzkmQ5kmUhm
UyZkh+c5PJJJzJMk8zk8hPknMmTPMMnkyeSczMkyTTJzJMk5JTmTNJJ5IczmSfJJOkJk5yeE
znM5nk5kkzmQzJ5JmSSTJKSZzCcnmfMkzkJ2Q5PkzKTyehPMySeZJkzPwnMnMzOZnJPJk5OT
JMzMyyZz4eTPOYZ5mZPDMk5JzJJnmSaSSbmeTMzkmSbJMyZmmTMySyT5knpkkzMzmHnyT5JJ
sOZ85M5IfhJ5M4eEyUhyZDOSTyGyTYeZMmZkk85Jk+SecyTOTmTMPIZycklkM5mZyGdIfJKb
Dk5MMnJyTznM5J5kmcmSkk5kmU5knnJ5JzOchnMJyTnJJmZJM5yHM8mTJKTnDPJyZhmZ85+S
kzMPM5mZPyZJmc5JyclMnnmTzJ8knTJM5JlmTkoZh5yHJJKTJmZmckk5OkkzmGZkmTIZ5JLh
zOZh/JmkmcycmSckPzJSTJyZMmnM8yaTyZyTmczpkzyZJMmZyZk5OQ5zPJmZ5JyZnMz4fk8m
ZJZJnznMyTMkh5JNnJMzzMmTyZ8wnychmhmZkmczM5PJTJpJJPQkyck0k55zMoclMkzkLyTy
TOaSSTkzMk5mZyZLJJ5DMyZ8MpnKQmhnNJmSTTMnznJJyeHkM8nJ5JySeZNJk0hknMnOZmZM
JzJmTOZJuGSeScyZhmZzPh8mQ2ZM+ZLzLJJ8knnMyTyTnKQhpMnDMk5mSZm5JOHIcwnJlMnJ
meZzJSZCeTJnPkk5JzJnJPOc5MzOcyTSTPJkyZzJnJMhzJMpDMpkzJD85yeSSTmSZJ5nJ5Cf
JOZMmeYZPJk8k5mZJkmmTmSZJySnMmaSTyQ5nMk+SSdITJzk8JnOZzPJzJJnMhmTyTMkkmSU
kzmE5PM+ZJnITshyfJmUnk9CeZkk8yTJmfhOZOZmczOSeTJycmSZmZlkznw8mecwzzMyeGZJ
yTmSTPMk0kk3M8mZnJMk2SZkzNMmZklknzJPTJJmZnMPPknySTYcz5yZyQ/CTyZw8JkpDkyG
cknkNkmw8yZMzJJ5yTJ8k85kmcnMmYeQzk5JLIZzMzkM6Q+SU2HJyYZOTknnOZyTzJM5MlJJ
zJMpzJPOTyTmc5DOYTknOSTMySZzkOZ5MmSUnOGeTkzDMz5z8lJmYeZzMyfkyTM5yTk5KZPP
MnmT5JOmSZyTLMnJQzDzkOSSUmTMzM5JJydJJnMMzJMmQzySXDmczD+TNJM5k5Mk5IfmSkmT
kyZNOZ5k0nkzknM5nTJnkySZMzkzJychzmeTMzyTkzOZnw/J5MySyTPnOZkmZJDySbOSZnmZ
Mnkz5hPk5DNDMzJM5mZyeSmTSSSehJk5JpJzzmZQ5KZJnIXknkmc0kknJmZJzMzkyWSTyGZk
z4ZTOUhNDOaTMkmmZPnOSTk8PIZ5OTyTkk8yaTJpDJOZOczMyYTmTMmcyTcMk8k5kzDMzmfD
5MhsyZ8yXmWST5JPOZknknOUhDSZOGZJzMkzNyScOQ5hOTKZOTM8zmSkyE8mTOfJJyTmTOSe
c5yZmc5kmkmeTJkzmTOSZDmSZSGZTJmSH5zk8kknMkyTzOTyE+ScyZMwotv/+FkIAzVO+OD5
yfq5+638p/2j/qL/o+aqvRCf6dO2n4/Pi7+1g7wAHJk8k4ZmSZJzCZMkyThJTmTNObk5nMk/
JJ0hMnOTMJnMmcMzJwySZzIZk8zPMnJZM5nk8z5kmchPkMk5JMzIeT4TwzJJ5k5zPzZnmecz
OSeTJycmSZhkhnJnPh5M85meZmTw8nk8zJnmSaEkkzDPJJmckkk2SZkzNOeZNkn8k9MmZmZz
DzmScySScOSeTJM5IfhnnOeclnmSmkk8hpJNITmTJmZJOTkmT5J5zJM85kuHSGcnJJZM5mGc
hk5DyQmTIZJyYZOTJJ5z5yfMkpycpk5kmUyZCZmSTkmTMnIZzCck5ySZnJM5yczyZMyk5wzy
cmYZmZkJhyYTJmYeZzMybycn85JZ5KZPPMmZknJJJKZJnJMpJJyUMw85D+WZzMz5JJZOkkzm
GZkmTIZOSS4czmYfyZpJnM8mdmfmSkmTkyZOHDOTJwnkzknM5nTJnkyZ8zmmTk5DnM8mZnJJ
MkknMzMh+TyUySyTPmnPMzyeZNnJMkmSTJknJJJyQnychmhmeSZzMzk+Uyack9CTJyTSTmSG
TJMOTMkzkLyTyTOaSfkzMzlMzkyWEkzIZkkknIZknMhNDOaTMkmmZPn5nk88hnk5PJOSTMyc
mSUhknMnOZmZM8yeT+Sbhk+ZzJmGZhyQ8hySZDSZM5mS8y5P5PnMpJ5JzlIQ0mThmSZJMkzD
mSThyHMJyZTJszPMvNJZuTJnPkk5JzJnJJzIcmTMznKSaSZ5MlJnOZZJSHMkykMymEzJDySZ
ySZJJOYSZnmWT5/J/kzzOeTJ5JwzMkyTmEyZJknCSnMmac3JzOZJ+STpCZOcmYTOZM4ZmThk
kzmQzJ5meZOSyZzPJ5nzJM5CfIZJySZmQ8nwnhmSTzJzmfmzPM85mck8mTk5MkzDJDOTOfDy
Z5zM8zMnh5PJ5mTPMk0JJJmGeSTM5JJJskzJmac8ybJP5J6ZMzMzmHnMk5kkk4ck8mSZyQ/D
POc85LPMlNJJ5DSSaQnMmTMyScnJMnyTzmSZ5zJcOkM5OSSyZzMM5DJyHkhMmQyTkwycmSTz
nzk+ZJTk5TJzJMpkyEzMknJMmZOQzmE5JzkkzOSZzk5nkyZlJzhnk5MwzMzITDkwmTMw8zmZ
k3k5P5ySzyUyeeZMzJOSSSUyTOSZSSTkoZh5yH8szmZnySSydJJnMMzJMmQycklw5nMw/kzS
TOZ5M7M/MlJMnJkycOGcmThPJnJOZzOmTPJkz5nNMnJyHOZ5MzOSSZJJOZmZD8nkpklkmfNO
eZnk8ybOSZJMkmTJOSSTkhPk5DNDM8kzmZnJ8pk05J6EmTkmknMkMmSYcmZJnIXknkmc0k/J
mZnKZnJksJJmQzJJJOQzJOZCaGc0mZJNMyfPzPJ55DPJyeSckmZk5MkpDJOZOczMyZ5k8n8k
3DJ8zmTMMzDkh5DkkyGkyZzMl5lyfyfOZSTyTnKQhpMnDMkySZJmHMknDkOYTkymTZmeZeaS
zcmTOfJJyTmTOSTmQ5MmZnOUk0kzyZKTOcyySkOZJlIZlMJmSHkkzkkySScwkzPMsnz+T/Jn
mc8mTyThmZJknMJkyTJOElOZM05uTmcyT8knSEyc5MwmcyZwzMnDJJnMhmTzM8yclkzmeRfx
//hZCAQgTvbE95r4ePle+kv7Pfw1/TDmqygQc+YLuf+Kz5Uf9YNXABzJM5CfIZJ5JmZDyfCe
GZJPMnOZ+bM8zzmZyTyZOTkyTMMkMsmc+HkzzmZ5mZPDyeScySZ5kmhJJMwzySZnJJJNkmZM
zTnmTZJ/JPTJmZmcw85knMkk8OSeTkzkh+Gec55MlIcmSnJJ5DSSaQ8yZMzJJyckyfJ85kmc
nMlMPIZycklkzmZnIZOQ8kJkyGScmGTkySec+ck8ySnJymTmSZTmQmZyeSZMychnMJyTnJJm
ckznJzPJkzKTnDPJyZhmZnJhzhKTMw8zmZk3kyTznJLJyUyeeZMzJOSSdMkzkmUmTkoZh5yH
8szmZnySSwnSSZzDMyTJkMnJJcOZzMP5M0kzmeTMsz8yUkycmTJw5nJk0nkzknM5nTJnkySc
zOcycnIcszyZmckkySZzMzIfk8lMkpJM+aczMzyeZNnJMk5MyZPJmcwnychmhmZkmczM5PlM
mnJOUJMnJNJOeHMzDkpkmcheSeSZzST8mZknKZnJksJJmQzJJJOQzM5kOhnDSZkk0zJ85yTy
eHkM8nJ5JySZmTkyaQyTmTnMzMmHmTMmcyTcMnzOZMwzM5IeQ5kyGkyZzMl5lkk/J85lJPJO
cpCGkycMyTJJkmZpkk4chzCcmUyaTM8zmaSyeTJnPkk5JzJnJJzJyZMzOcpJpJnkyUmcyZZJ
SHMkykMymEzJD5JnJmSSTmSZnmWTyfknzkzzOeTJ5JwzMkyTmEyZJknCSnMmac3JzOZJ8kk6
QmTnJmEzmTOZmTmSTOZDMnmZyZOSkmczyeZ8yTOQnyGSeSZmQ8nwnhmSTzJzmfmzPM85mck8
mTk5MkzDJDLJnPh5M85meZmTw8nknMkmeZJoSSTMM8kmZySSTZJmTM055k2SfyT0yZmZnMPO
ZJzJJPDknk5M5IfhnnOeTJSHJkpySeQ0kmkPMmTMyScnJMnyfOZJnJzJTDyGcnJJZM5mZyGT
kPJCZMhknJhk5MknnPnJPMkpycpk5kmU5kJmcnkmTMnIZzCck5ySZnJM5yczyZMyk5wzycmY
ZmZyYc4SkzMPM5mZN5Mk85ySyclMnnmTMyTkknTJM5JlJk5KGYech/LM5mZ8kksJ0kmcwzMk
yZDJySXDmczD+TNJM5nkzLM/MlJMnJkycOZyZNJ5M5JzOZ0yZ5MknMznMnJyHLM8mZnJJMkm
czMyH5PJTJKSTPmnMzM8nmTZyTJOTMmTyZnMJ8nIZoZmZJnMzOT5TJpyTlCTJyTSTnhzMw5K
ZJnIXknkmc0k/JmZJymZyZLCSZkMySSTkMzOZDoZw0mZJNMyfOck8nh5DPJyeSckmZk5MmkM
k5k5zMzJh5kzJnMk3DJ8zmTMMzOSHkOZMhpMmczJeZZJPyfOZSTyTnKQhpMnDMkySZJmaZJO
HIcwnJlMmkzPM5mksnkyZz5JOScyZyScycmTMznKSaSZ5MlJnMmWSUhzJMpDMphMyQ+SZyZk
kk5kmZ5lk8n5J85M8znkyeScMzJMk5hMmSZJwkpzJmnNyczmSfJJOkJk5yZhM5kzmZk5kkzm
QzJ5mcmTkpJnM8nmfMkzkJ8hknkmZkPJ8J4Zkk8yc5n5szzPOZnJPJk5OTJMwyQyyZz4eTPO
ZnmZk8PItpT/+FkIBSdO9N/1nfZl9zf4Evj1+d/6z+asag2X4zO6f4xPtoAkws+AEySZ5kmh
km5nnM7JyTZmZMk0yZkkmSTmSSehkkzMzmHn59Jk2cz5yZyQ/DOSZw8JkyHJkMmSTwhpJNnn
MmZ5PPOfk+cyTOTmTMPIZycklkM5mZyGdh+abDk5MMnPJPOZMySTmSZkmShJOZJlOZPTnpJ/
nJnM8k5ySZmSTOchzPJkySk5wzz+YZmfOfmkzMPMyYZk5MmSZJJOScnJTJ55Sfz5M6ZmcnLM
nJQzDzkOSSFIZJMwzOSScJ0kmczMpJnmeSS5zOZhzyGaSZzCcmSZJD5DJSTJyZyaczk5pPJn
JOU5nmTOSZJMmZJJmTk5DlmeTM/nz+Znw/JySmSUkmHwmZMyTMkh5k2ckzPMyZNn+ZPk5DOG
ZJkmTMzMkzIUMnJJJyhJnk6ZzzlMoWSmTnIXJJ5CZyZJJOSTDJOZmcmSyfwz/8MpnKQ6Gc0m
ZJNMyeQ5JJJych5DPJyeScklzJpMmkMk5k5zMzJhOZMyZMyTyGSZknMmZlM5nz54aTmczJeZ
ySZMkkycMyTyTmSkIaTPDMn9JzNMknDkOYeTKZOQzPMOYTJkJyTJnPkk5JzJTknnOclMznKS
aSZOTJkzhkzkmQ5kmUhmUzTM/Ocnk5OZ5mZmSGZCeSSZJMmHmGTyZPJOfk0nTJ/pmklOZM0M
nkhzMmSZMkk6QmTnJTDnOZzPJzJJnMhmTzMySSZJkmHMJknJhzMkzkPZLPzmUnk2hPMySeZJ
kzJ5CZMnDMzmZyTyZ5PMkpmZlkpz4eTOTkhmZmZPDMk5JzJJnmSaGSbmeczsnJNmZkyTTJmS
SZJOZJJ6GSTMzOYefn0mTZzPnJnJD8M5JnDwmTIcmQyZJPCGkk2ecyZnk885+T5zJM5OZMw8
hnJySWQzmZnIZ2H5psOTkwyc8k85kzJJOZJmSZKEk5kmU5k9Oekn+cmczyTnJJmZJM5yHM8m
TJKTnDPP5hmZ85+aTMw8zJhmTkyZJkkk5JyclMnnlJ/PkzpmZycsyclDMPOQ5JIUhkkzDM5J
JwnSSZzMykmeZ5JLnM5mHPIZpJnMJyZJkkPkMlJMnJnJpzOTmk8mck5TmeZM5JkkyZkkmZOT
kOWZ5Mz+fP5mfD8nJKZJSSYfCZkzJMySHmTZyTM8zJk2f5k+TkM4ZkmSZMzMyTMhQyckknKE
meTpnPOUyhZKZOchcknkJnJkkk5JMMk5mZyZLJ/DP/wymcpDoZzSZkk0zJ5DkkknJyHkM8nJ
5JySXMmkyaQyTmTnMzMmE5kzJkzJPIZJmScyZmUzmfPnhpOZzMl5nJJkySTJwzJPJOZKQhpM
8Myf0nM0yScOQ5h5Mpk5DM8w5hMmQnJMmc+STknMlOSec5yUzOcpJpJk5MmTOGTOSZDmSZSG
ZTNMz85yeTk5nmZmZIZkJ5JJkkyYeYZPJk8k5+TSdMn+maSU5kzQyeSHMyZJkySTpCZOclMO
c5nM8nMkmcyGZPMzJJJkmSYcwmScmHMyTOQ9ks/OZSeTaE8zJJ5kmTMnkJkycMzOZnJPJnk8
ySmZmWSnPh5M5OSGZmZk8MyTknMkmeZJoZJuZ5zOyck2ZmTJNMmZJJkk5kknoZJMzM5h5+fS
ZNnM+cmckPwzkmcPCZMgvd3/+FkIBi5O8z7z3/SM9UX2CfbW9634jeas9wsf4sfCx5cvpt/c
QyiACaZPCGkk0h5kyZkkk5OSZPk+cyTPOZKYdJnJySWTOZhnIZOQ5JCZMhknJhk5ySec+cn8
kpzymTmSZTJkJmGSSZJkySchnMJyTnJJmczOcnM8mTMpOcM8nJmGZmZCYcmEyZmHmZMzJvJZ
/nJLPJTJ55kzMk5JJJTJM5JlJk5KFMPOQ/lmczP5JJYcySZkwzMkyZDJySXDmczDnkzSTOZ5
M7M/MlJMmSZMnDhnJk4TMmck4U5nTJnkpz5nNMnJyGSzOSZmckkySSczMyH5OSUySyc+aczM
zyeZNnJMkmTMmScJJJzCZychmhmeTnMzOT5TJpyTlCTJyTQk5khkwkw5KZJnIXknkmc0n85S
mcpmcmSkJJmQzJJJJkMyTmQ6GcNJmSTTMnz8zyeeQzycnknJJmZOTJKQyTmTnMzMmHlJTJ/J
NwyfM5kzDMw5IeQySTIaTJnMyXmWSfyfOZSTyTnKQmkycMyTJJkmGHMknDkOYeTKZ0mZ5l5p
LNyZM58knJOZM5JOZDkyZmc5STSTPJkpM5ZlklIcyTKQzKYTMkOSSZwkmSSTmEmZ5lk+fyf5
M8znkyZknDJMkyTmEyZJknCSnM5pzcnM5n+Z6QmTmSZhM5kzhmZOGSTOZDMnmZ5nmkmczz5n
zJM5CfIZJySZmQzJzCeGZJPMnOZ+bM8zzmZyTyZOTkyTMMkM5M4cw8meczPMzJ4eTyeZkzzJ
NCSSZIZ5JMzkkkmyTDJmac8ybJP5npkzMzMmHJzJOZJJOHJPJkmckPwzznPOSk8pKaZPCGkk
0h5kyZkkk5OSZPk+cyTPOZKYdJnJySWTOZhnIZOQ5JCZMhknJhk5ySec+cn8kpzymTmSZTJk
JmGSSZJkySchnMJyTnJJmczOcnM8mTMpOcM8nJmGZmZCYcmEyZmHmZMzJvJZ/nJLPJTJ55kz
Mk5JJJTJM5JlJk5KFMPOQ/lmczP5JJYcySZkwzMkyZDJySXDmczDnkzSTOZ5M7M/MlJMmSZM
nDhnJk4TMmck4U5nTJnkpz5nNMnJyGSzOSZmckkySSczMyH5OSUySyc+aczMzyeZNnJMkmTM
mScJJJzCZychmhmeTnMzOT5TJpyTlCTJyTQk5khkwkw5KZJnIXknkmc0n85SmcpmcmSkJJmQ
zJJJJkMyTmQ6GcNJmSTTMnz8zyeeQzycnknJJmZOTJKQyTmTnMzMmHlJTJ/JNwyfM5kzDMw5
IeQySTIaTJnMyXmWSfyfOZSTyTnKQmkycMyTJJkmGHMknDkOYeTKZ0mZ5l5pLNyZM58knJOZ
M5JOZDkyZmc5STSTPJkpM5ZlklIcyTKQzKYTMkOSSZwkmSSTmEmZ5lk+fyf5M8znkyZknDJM
kyTmEyZJknCSnM5pzcnM5n+Z6QmTmSZhM5kzhmZOGSTOZDMnmZ5nmkmczz5nzJM5CfIZJySZ
mQzJzCeGZJPMnOZ+bM8zzmZyTyZOTkyTMMkM5M4cw8meczPMzJ4eTyeZkzzJNCSSZIZ5JMzk
kkmyTDJmac8ybJP5npkzMzMmHJzJOZJJOHJPJkmckPwzznPOSk8pKaZPCGkk0h5kyZkkk5OS
ZPk+cyTPOZKYdJnJySWTOZhnIZOQ5JCZMhknJhk5ySec+cn8kDeh//hZCAcpTvHq8mry+fOU
9Dz08PWv9njmrJIOjeAvtkeHn9WgW4JdABKZOZJ05kOYckmSZMknIZzCck5ySZnMznJzPJnM
pOcM88mYZmZkJhySEyZmHkmTMybyWf5ySzyUyeeZMzJOSSSUkkzkJmSSclDMPOQ/lmc8/kk2
ekkzmGZkmTIZJkkshzOZhzyZpJnM8mdmfmSkmTkyZOHDOQyTCZkzJJwzJnTJnksz5nNMnPIc
szkmZnJJMkkmSTMyHmTklMkpJz5pzzKeTZk2ckySZMyZJwkknJCZychnDM8nOZmcnZTmnJOU
JMnJNCTnIZMJMOTMkzkLkk8kzmkn5ylM9MzkyWSTMhmSSSTIZknMhNDOGkzJJpmT5+fk88h+
Tk8k5JMzJyZJSGScyZMmZmTDzJcnuSbhz5nMmYZmHJDyHJJkNJkzkkkvMsk/k+cyknmc5STS
Z4ZkmSTJMw5kk4chzCcmUzpPPMvNJZuTJnPkk5JySZyScyHJkzM5ykmkmeTJSZZZlklhzJyk
MymEzJDkkmcJJkkk5hJkmZlk8n8n+TPM5cmTyThmZJknMJkyTJOElJmTNObk5nM/zPSEzzkz
DnMmcMyScMkmcyGZPMzzPNkzmefM+cmchPkMk5JMzIZkOYTwzJJ5k5zPzZnmeczOSeTJycmS
ZhkhmSZw5h5M5OYfmZk2Hk8nnkzzJNCSSZIZ5JMzkkkmyTDJmac8ybJP5npkzMzOYcnMk5kk
k4TJDyGSZyQ/DPOc85LPMlNOeQ0kmkPMmTMkknIckyfJPOZJnJzJcOkPk5JsmczM5DJyHkhM
mQyTkwycJkk8585P5JTnlMnMk6cyHMOSTJMmSTkM5hOSc5JMzmZzk5nkzmUnOGeeTMMzMyEw
5JCZMzDyTJmZN5LP85JZ5KZPPMmZknJJJKSSZyEzJJOShmHnIfyzOefySbPSSZzDMyTJkMky
SWQ5nMw55M0kzmeTOzPzJSTJyZMnDhnIZJhMyZkk4ZkzpkzyWZ8zmmTnkOWZyTMzkkmSSTJJ
mZDzJySmSUk58055lPJsybOSZJMmZMk4SSTkhM5OQzhmeTnMzOTspzTknKEmTkmhJzkMmEmH
JmSZyFySeSZzST85SmemZyZLJJmQzJJJJkMyTmQmhnDSZkk0zJ8/PyeeQ/JyeSckmZk5MkpD
JOZMmTMzJh5kuT3JNw58zmTMMzDkh5DkkyGkyZySSXmWSfyfOZSTzOcpJpM8MyTJJkmYcySc
OQ5hOTKZ0nnmXmks3JkznySck5JM5JOZDkyZmc5STSTPJkpMssyySw5k5SGZTCZkhySTOEky
SScwkyTMyyeT+T/JnmcuTJ5JwzMkyTmEyZJknCSkzJmnNyczmf5npCZ5yZhzmTOGZJOGSTOZ
DMnmZ5nmyZzPPmfOTOQnyGSckmZkMyHMJ4Zkk8yc5n5szzPOZnJPJk5OTJMwyQzJM4cw8mcn
MPzMybDyeTzyZ5kmhJJMkM8kmZySSTZJhkzNOeZNkn8z0yZmZnMOTmScySScJkh5DJM5Ifhn
nOeclnmSmnPIaSTSHmTJmSSTkOSZPknnMkzk5kuHSHyck2TOZmchk5DyQmTIZJyYZOEySec+
cn8kpzymTmSdOZDmHJJkmTJJyGcwnJOckmZzM5yczyZzKTnDPPJmGZmZCYckhMmZh5JkzMm8
lnB5E//4WQgIBE7w6/FI8bTyLvK280zz7vSc5qyGDU/jF7vvh0+qYHGCfoAElnkpk88pPMk5
JJJTJM5CZkknJhmHnIfyzOZn8kmz0kmcwzMkyZDJySWQ5nMw55M0kzmeTOzPzJSTPJkycOGc
mThPJmSThmTPMmckySfM5pk55DlmeTMzkkmSSTmZmQ8yckpklJJnzTmZmeTZk2ckyTkzJk8k
knJCZychhwzMyTOZmcnSU5pyT0JM8k0JOchkwkw5MyTOQuSTyTOaSfkymZ6ZnJksk5kMySST
kMyTmQ6GcJSZkk0zJ85zPJ55D8nJ5JySZmTkySkMk5kyZMzMmHmTMnzJNw58zmTMMzOSHkOS
TIaTJnJJJeZZJPyfOZSTzOcpJpM8MyTJJkmYcyScOQ5hOTKZOTM8yzNJZuTJnPkk5JzJnJJz
IcmTMznCkmkmeTJSZyzLJLDmTlIZlMOZIeSc5JMkknMJMkzM5PJ/J85M8zlyZPJOGZkmScwm
TJMk4SUmZM058nM5k/mekJnnJTDnMmcMzJwySZzIZk8MzJMnJSTOZ58z5yZyH5Mk8kzMh5OY
TwzJJ5k5zPzZnmeczOSeTPJyZJmGSGWTOHMPJnJzDPMzJ4eTyeZkzzJNCSSeGeSTM5JJJskw
yZJpzMyaST+Z6ZMzMzmHnMk5kknhyQ8hkmckPwzznPOSk8yU055DSSaQ8yZMySScnJMnyTw5
kmcnMlMOkPk5JLJnMzOQzyHkhMmQyTkwycJkk8585J5klOeUycyTpzIczk8kyZk5DOYTknOS
TMySZzk5nkzmUnOGeeTMMzMyEw5MJkzMPJMmGZNOTJPOcks8lMnnlJ5knJJJKZJnITMkk5MM
w85D+WZzM/kk2ekkzmGZkmTIZOSSyHM5mHPJmkmczyZ2Z+ZKSZ5MmThwzkycJ5MyScMyZ5kz
kmST5nNMnPIcszyZmckkySSczMyHmTklMkpJM+aczMzybMmzkmScmZMnkkk5ITOTkMOGZmSZ
zMzk6SnNOSehJnkmhJzkMmEmHJmSZyFySeSZzST8mUzPTM5MlknMhmSSSchmScyHQzhKTMkm
mZPnOZ5PPIfk5PJOSTMycmSUhknMmTJmZkw8yZk+ZJuHPmcyZhmZyQ8hySZDSZM5JJLzLJJ+
T5zKSeZzlJNJnhmSZJMkzDmSThyHMJyZTJyZnmWZpLNyZM58knJOZM5JOZDkyZmc4Uk0kzyZ
KTOWZZJYcycpDMphzJDyTnJJkkk5hJkmZnJ5P5PnJnmcuTJ5JwzMkyTmEyZJknCSkzJmnPk5
nMn8z0hM85KYc5kzhmZOGSTOZDMnhmZJk5KSZzPPmfOTOQ/JknkmZkPJzCeGZJPMnOZ+bM8z
zmZyTyZ5OTJMwyQyyZw5h5M5OYZ5mZPDyeTzMmeZJoSSTwzySZnJJJNkmGTJNOZmTSSfzPTJ
mZmcw85knMkk8OSHkMkzkh+Gec55yUnmSmnPIaSTSHmTJmSSTk5Jk+SeHMkzk5kph0h8nJJZ
M5mZyGeQ8kJkyGScmGThMknnPnJPMkpzymTmSdOZDmcnkmTMnIZzCck5ySZmSTOcnM8mcyk5
wzzyZhmZmQmHJhMmZh5JkwzJpyZJ5zklnkpk88pPMk5JJJTJM5CZkknJhmHnIfyzOZn8kmz0
kmcwzMkyZDJySWQ5nMw55M0kzkA8kf/4eQgJCkMXTvBH8H/wxvEc8YHx9fJ38wbmtO76p8gL
zcfnEAv/+8GhAAZSZ5IZKSZMkyZOHDOTJoTyU5JwpkzoZzklJJkzOcycnIZLM5JmZyScmZzM
8hcyckpklJOHw0OZmZkk5MnJyTJOTMmTw5nMOcnIU4Uzyc5mZknkoZNMknKE54TwznIcwzCy
Uyc5CySTyTOaTzhMwpJzMzhMlIczIZkyTyGUzlIdDOGk8kmmZPnOSeTkPIZ5OTyTkkpmTkya
QpJzJzmZmTDykpkyZknkMnMzmTMMzOSckOZMhUmTOZkvMsn8k8nDMk8zJkpCaTJkMyTJmThm
mSThyHMPJSmeTM8yzNCUhskyZw+ZOScyZyTznOSmZzhSdJzyZKTOFJlklIcycpCmUw5knJnO
E8nJzPPMyknk/JOZyZ5hkpkyeScMzJMnmTJk5nCSnM5oc8k5nMkyZJOUhwmTJKSHDmTOGZk4
ZJM5kMz4eZmTJKSYcw5JyZzMkzkPyUnkkzKQ8nMPmZPyk5zPw0meGZnDM4T5MnJyZJmGSGUk
oc5h5M5OZTzMyeHk5J5kkzzJNDJOSGeczOTkmkzCnM0OZmTSSczJPQyZmZmTDk5k8yZPDmeS
znMN4Zyc4eHJSHJkKcyeE0kmkOTJkzMknJycnyfOZJnJzJTDyGcmSSWEzhmGchnkOSTTSFk5
KFJw5JPOczk+ZJTJMlDJzJMwyZDmHJ5OTMnJnMNknOTMzJmc5OZ5MmZQnJhnnkzDMzOcOcNJ
mYXMpMMyaclJMk5ySk5JSSZh5SZmTyTOmSZycpMnJQph5yHJykM5mZmSSThzJmZMMzJMmQp5
JLJzOZhZ5M0kzmeTMpM8kMlJMmSZMnDhnJk0J5Kck4UyZ0M5ySkkyZnOZOTkMlmckzM5JOTM
5meQuZOSUySknD4aHMzMyScmTk5JknJmTJ4czmHOTkKcKZ5OczMyTyUMmmSTlCc8J4ZzkOYZ
hZKZOchZJJ5JnNJ5wmYUk5mY4tU=""")
BAD_AAC = _b64vb.b64decode("""//EQgCp//N4CAExhdmM2Mi4yOC4xMDIAQlYf/////gCUucNIunSqWeN19X0kukknjzzJJOyHhAgt
q2cxZhxLFbatm2sR5q7d9i9F+WwUGauNdxffSboEvBw2rp9BQwN47S37srMOLek+teK8xck7G1rm
rRutsw5ezDmrFcW2bo7WuYsu4thNNUzMU8zFufC3O61u67Xda3da3XbnXbnXbnXa3Xa3da3Xa3Xa
3Xa3Xa3Xa3Xa3Xa3GJKJKJKJKJKtba1trW2tZ1rOmziSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiS
iSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiX3n3nySninn3n3n3n3n3n4ooooooooooooooooooooo
oooooooooooooooooopQfk8WnSqWeN19X0kukknjzzJJOweECAAAAAAAAAAAAAAAAAAAAAA4//EQ
gDQ//CFMbP4H/n/n/kTaabrVVIJuVGKO9TZv/T/y6uPDV3Lf1/f240F0//b/1a41Sj1/+3/nrjjR
Sg7e0owDtbBnZ2dtJZ1NitjAjb2QnIgP0hMBH1nTdA159z2G8O6x0baX69Qtijay/VaFsUbHRtZj
n1VTQq5SqUmjKk0SUuJKcf8kJ/VtDBKUJCUqIGBkpw4cmCQaVmGbJKEhNeWuvJfrSs1IRGPEE8Xo
sHgELXDsGmE4XKyMlsfkoUp+ET0lshNBRZScRN2BIHfdYeXM5812xwy++WZfxvEbpm/ZNT0irbXi
LO07h6/0FR5K98lVrPXI9pm2BqVRUKrqW3aGzEBAzEsk0ky8UW5blp3U101kOCjLEn/aibSFCWok
vjV9ySRUqmaaD39UlC10iinaXOKiqoK7V310rrrp3V3kvf26dffxfbu09qynOsjXp3DQLYzJctdu
Pbt3TVtJrkvcyaQYkch2j36Hv0Pfp/6f+XVzh23cvn+v7+3GgJ/+3/q1xqlHr/9v/PXHGigAAYGA
AAAAAAAAAAAAAAAAAABw//EQgCl//CF7D/////8AP9upkFQmhIOndtd5x67/bx/v9TWpddKkXkzi
c0j2osBS327Y3ZXF2LX/dO4frvrP1HHoeuY6+xfJEgFuatjSieSWlKRMPHofsuzcBHt1uZ+9a+pd
rcXfVY4ey/mf7v939r8DjSK96t/O/nffdasRbGy7TtOU/U7bKkuPerffejcax0tjZc52nacTGkjS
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""")
VVID_WEBM = _b64vb.b64decode("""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
R3IkRVIkRXIkBwgNWQUAyAAACADAMRxDUiTHsixN8zRP8zTREz3RMz1VdEUXCA1ZBQAAAgAI
AAAAAADAkAxLsRzN0SRRUi3VUjXVUi1VVD1VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV
VVVVVVXVNE3TNIHQkJUAABkAACNBBhmEEIpykEJuPVgIMeYkBaE5BqHEGISnEDMMOQ0idJBB
Jz24kjnDDPPgUigVREyDjSU3jiANwqZcSeU4CEJDVgQAUQAAgDHIMcQYcs5JyaBEzjEJnZTI
OSelk9JJKS2WGDMpJaYSY+Oco9JJyaSUGEuKnaQSY4mtAACAAAcAgAALodCQFQFAFAAAYgxS
CimFlFLOKeaQUsox5RxSSjmnnFPOOQgdhMoxBp2DECmlHFPOKccchMxB5ZyD0EEoAAAgwAEA
IMBCKDRkRQAQJwDgcCTPkzRLFCVLE0XPFGXXE03XlTTNNDVRVFXLE1XVVFXbFk1VtiVNE01N
9FRVE0VVFVXTlk1VtW3PNGXZVFXdFlXVtmXbFn5XlnXfM01ZFlXV1k1VtXXXln1f1m1dmDTN
NDVRVFVNFFXVVFXbNlXXtjVRdFVRVWVZVFVZdmVZ91VX1n1LFFXVU03ZFVVVtlXZ9W1Vln3h
dFVdV2XZ91VZFn5b14Xh9n3hGFXV1k3X1XVVln1h1mVht3XfKGmaaWqiqKqaKKqqqaq2baqu
rVui6KqiqsqyZ6qurMqyr6uubOuaKKquqKqyLKqqLKuyrPuqLOu2qKq6rcqysJuuq+u27wvD
LOu6cKqurquy7PuqLOu6revGceu6MHymKcumq+q6qbq6buu6ccy2bRyjquq+KsvCsMqy7+u6
L7R1IVFVdd2UXeNXZVn3bV93nlv3hbJtO7+t+8px67rS+DnPbxy5tm0cs24bv637xvMrP2E4
jqVnmrZtqqqtm6qr67JuK8Os60JRVX1dlWXfN11ZF27fN45b142iquq6Ksu+sMqyMdzGbxy7
MBxd2zaOW9edsq0LfWPI9wnPa9vGcfs64/Z1o68MCcePAACAAQcAgAATykChISsCgDgBAAYh
5xRTECrFIHQQUuogpFQxBiFzTkrFHJRQSmohlNQqxiBUjknInJMSSmgplNJSB6GlUEproZTW
UmuxptRi7SCkFkppLZTSWmqpxtRajBFjEDLnpGTOSQmltBZKaS1zTkrnoKQOQkqlpBRLSi1W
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
jPCBLg==""")


# FLAC-S1: <audio> FLAC. f1.flac = 880 Hz 3.0 s
# 44.1 kHz stereo native; f2.flac = 440 Hz 3.0 s
# 22.05 kHz mono native; f3.oga = 660 Hz 3.0 s
# 48 kHz stereo Ogg-FLAC; bad.aac = AAC Main,
# the refused-codec leg. ffmpeg/flac, base64 below.
FLAC = """<!DOCTYPE html>
<html><head><title>Flac Page</title></head>
<body>
<h1>Flac Element</h1>
<audio id="fa" src="f1.flac" controls></audio>
<audio id="fb" controls><source src="f2.flac"></audio>
<audio id="fc" src="f3.oga" controls></audio>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var fa = document.getElementById("fa");
var fb = document.getElementById("fb");
var fc = document.getElementById("fc");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
console.log("FLAC init faDur=" + f2(fa.duration) +
  " fbDur=" + f2(fb.duration) +
  " fcDur=" + f2(fc.duration) +
  " ready=" + fa.readyState + "/" + fb.readyState +
  "/" + fc.readyState +
  " paused=" + fa.paused +
  " badReady=" + bad.readyState);
fa.addEventListener("loadedmetadata", function() {
  lm++; console.log("FLAC lm fa dur=" + f2(fa.duration));
});
fb.addEventListener("loadedmetadata", function() {
  lm++; console.log("FLAC lm fb dur=" + f2(fb.duration));
});
fc.addEventListener("loadedmetadata", function() {
  lm++; console.log("FLAC lm fc dur=" + f2(fc.duration));
});
bad.addEventListener("error", function() {
  console.log("FLAC bad error ready=" + bad.readyState);
});
fa.addEventListener("timeupdate", function() { tu++; });
fa.addEventListener("play", function() {
  console.log("FLAC ev play paused=" + fa.paused);
});
fa.addEventListener("ended", function() {
  console.log("FLAC ev ended ct=" + f2(fa.currentTime) +
    " paused=" + fa.paused + " ended=" + fa.ended +
    " tu=" + tu);
  fb.play().then(function() {
    console.log("FLAC fb playing paused=" + fb.paused);
  }, function(e) {
    console.log("FLAC fb playerr " + e.name);
  });
  setTimeout(function() {
    console.log("FLAC fb ct=" + f2(fb.currentTime));
    fb.pause();
    fc.play().then(function() {
      console.log("FLAC fc playing paused=" + fc.paused);
    }, function(e) {
      console.log("FLAC fc playerr " + e.name);
    });
    setTimeout(function() {
      console.log("FLAC fc ct=" + f2(fc.currentTime));
      fc.pause();
      console.log("FLAC DONE lm=" + lm);
    }, 900);
  }, 900);
});
setTimeout(function() {
  console.log("FLAC start lm=" + lm);
  fa.play().then(function() {
    console.log("FLAC fa playing paused=" + fa.paused);
  }, function(e) {
    console.log("FLAC playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = fa.currentTime;
    console.log("FLAC fa ct1=" + f2(ct1));
    fa.pause();
    setTimeout(function() {
      console.log("FLAC fa frozen ct=" +
        f2(fa.currentTime) + " d=" +
        f2(fa.currentTime - ct1));
      fa.currentTime = 2.2;
      console.log("FLAC fa seek ct=" +
        f2(fa.currentTime));
      fa.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""

import base64 as _b64fl
F1_FLAC = _b64fl.b64decode("""ZkxhQwAAACISABIAAAPbAAU7CsRC8AACBMxwNnLUeErdFs+mCBYbyvCyBAAALg0AAABMYXZmNjIu
MTIuMTAyAQAAABUAAABlbmNvZGVyPUxhdmY2Mi4xMi4xMDKBACAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAD/+FmIAIpMAAABaQLOBCcFcAaiB7rmrooLR9wLo39w8Eyh
tUACTM88k8J4TmTkk8hDyYcpMynPCc4c5OHQ5KTDklmTnLCSlJOSFJIUk5A9JM2Sk4Z8mFnDzIaE
yHMnNOZyfMLkOSHJmSnJzMpmSUzPIWZkyZJPJDmXDMymZNJMhYTJzMwznDk5ksk5kyeQ0kkJkkhL
OHnJ6Epk5oSTMzJIbCZkJsM88oZcMzyZkydIZSZnkOZkzJJNJDwnCHkJTkk85OHiE4eHMykPJJoY
aEshsn5MzITnJCkzJQ5MpKcynKHMmQ5ySTNIZkyzzMzPOGmQ4ZTCeQ8zNMOZzOZJySFhmYT4cwpM
p4ZZmmTmZmZyQ5DJSTLMyknMmQ1gZpDMoQ8zMzOHz4ZyZwyknhPkhySmZzyYVJnmSSkMk0MmUyHm
ZlMnmTmZyTkMw0w80OZIhyZyTzkMzIckzPkNMmTKSFyQpyFkmYYSUzJ8nlJLOSTM5MyZh5JJKZCb
JDTTCzkOGZwzk8J8ykkuShzPMkNMyhSZJmZw0zMmklhKSSZwpJyZCyZPJJTJLM5MzwzkmTMJ5Mz+
ZTJpw5OTJIVDJnhPmeT5POSZ5kKSWSkOk8znyQ9CTMhTJklMCUyeHJ88MlOTyGknkmHPCyZT4bkJ
5OGZKEzCc8JzyWSUmZNJMJmGQwsM5hQpDnMpJp+QuQzmSZmSaGeTTOT5hSHOSYeQmcyZ81ISfCaS
ZnJDwkkuEKTnmTNJJSUyTMJMMw5JnycyWZnJsJNhhSE5yE2SZlDmUhSkNDyTMh4cMk8k+Qsn8yXM
k8hpJMnJJ8k+ZznKckzkKcOSGdCT5M7DPISzDkOEzmQkswlM/J4bDMoSmGckk5hJZJmeeSeE8JzJ
ySeQh5MOUmZTnhOcOcnDoclJhySzJzlhJSknJCkkKScgekmbJScM+TCzh5kNCZDmTmnM5PmFyHJD
kzJTk5mUzJKZnkLMyZMknkhzLhmZTMmkmQsJk5mYZzhycyWScyZPIaSSEySQlnDzk9CUyc0JJmZk
kNhMyE2GeeUMuGZ5MyZOkMpMzyHMyZkkmkh4ThDyEpySecnDxCcPDmZSHkk0MNCWQ2T8mZkJzkhS
ZkocmUlOZTlDmTIc5JJmkMyZZ5mZnnDTIcMphPIeZmmHM5nMk5JCwzMJ8OYUmU8MszTJzMzM5Ich
kpJlmZSTmTIawM0hmUIeZmZnD58M5M4ZSTwnyQ5JTM55MKkzzJJSGSaGTKZDzMymTzJzM5JyGYaY
eaHMkQ5M5J5yGZkOSZnyGmTJlJC5IU5CyTMMJKZk+TyklnJJmcmZMw8kklMhNkhpphZyHDM4ZyeE
+ZSSXJQ5nmSGmZQpMkzM4aZmTSSwlJJM4Uk5MhZMnkkpklmcmZ4ZyTJmE8mZ/Mpk04cnJkkKhkzw
nzPJ8nnJM8yFJLJSHSeZz5IehJmQpkySmBKZPDk+eGSnJ5DSTyTDnhZMp8NyE8nDMlCZhOeE55LJ
KTMmkmEzDIYWGcwoUhzmUk0/IXIZzJMzJNDPJpnJ8wpDnJMPITOZM+akJPhNJMzkh4SSXCFJzzJm
kkpKZJmEmGYckz5OZLMzk2EmwwpCc5CbJMyhzKQpSGh5JmQ8OGSeSfIWT+ZLmSeQ0kmTkk+SfM5z
lOSZyFOHJDOhJ8mdhnkJZhyHCZzISWYSmfk8NhmUJTDOSScwkskzPPJPCeE5k5JPIQ8mHKTMpzwn
OHOTh0OSkw5JZk5ywkpSTkhSSFJOQPSTNkpOGfJhZw8yGAAAALts//hZiAGNTPyS/fP/WwDFAi0D
jQTd5q6rCxHad6dnbxBP4a6ACZOHMmcnzC5DkhyUyU5OZmZklJM8hZnyZJPJDmFwzMzMmkmQsmTT
MwznDk5ksk5kyeQ3JDeSWcPDk+Epk5oZzM5IbCZkJsM5MyhlwzPJnMnSGUmSeQ5mTMkk0kPCcJ5C
U5JOTk4SSITh4czKTyToYcJZDYTPJmZJzkhSUyUOTKSnMpMocyZDnJJKaQzJlk5mZnmQ0yFhlMJc
hczNMJmczmSckhZnhPhzCkynhnM0yczMzOSFkMlJMszKScyZDWBmkMyk8zJMzh5PhnJnDKSeE+SH
JKZnDySFSZ5kkpMk0MmUyHmZmZPMnMzklkzDTDzQ5kocmck85CmZDkmZ8hpkyZSQuSU8LJPMJKZk
+TyknOSTM5MyZh5JJKZCeSHOYWchzM4ZyeEzmUkJclDmeZhpmUKTMzM4aSZk5JYSkmZwpJyZCyZP
JJTJOYc5lwzSTJmE8mYfkymTThycmSQqGTPCczPCfJ5yTPKQpJZKQzCeEnPkh6EmZKcySmBKZOQ5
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
TM4Uk5MlkyeSSmScw5MzwzSTJ4TyZh+TKZNOHJyZJCoZM8JzM8J8nnJM8pCklkpC5PDOfJD0JMyF
PklMCUychycycMlOTyGknkmHPDkzJyEskJ5OGZKfCc8JzwlklJmTSTCZlJhZnMKFIcyZSTh+QuQz
meeSaGZk0zk+YUhzkmHkJnMmeQnISfCaSZnk6EklwhSWTmTNJJSUyTKGYUw5JnycyWSZybCTYYWE
5yE2SZlDmUhlISh5JmTw4ZPknkhZJyZkuZJ5DSSUnJJ8k+EnOcpyc5CnNkzoSfJnwzyELMOTnOcJ
LMJST5J4bDMoSmZySTmElkmZOZknhPCc5ySfIecOUmZmTwnOHPOHQ5KTDkJYZJmSwkpSTkhZhSSy
B6SZslJwzMkws4eZDQ5CzJw5kzk+GFyHJDkpkpyczMzJKSZyQszmTJJ5Icy4ZmZmTSTIWEyaZmGc
0OTmSyTmTJ5DTJDeSWcPDk+Epk5oSTMzJIbDmQmwzkzKGXDM8mcydIZZknkOZkzJJNJDwnCeQl5J
POThJIhOHhzMpAAAAP9P//hZiAODTPb79+f49Pod+178sv4T5q6ZDMvU46JvlYAoIbJADQw4SyGw
meTMyE5yQpMyUOTKSkzKcocyZDnJJKaQzJlnmZmeZDTIcMphPIeZmmHM5nMk5JCwzwnw5hSZTwyz
NMnMzMzkhZDJSTLMyknMmQ1gZpDMpDkzMzOHk+GcmcMpJ4T8hySmZzyYVJh5kkpDJNDJ0yGzMzMn
Jk5mck5Mw0w80OZIhyZyTk5CmZDkmZ8hpkyZSQuSFOQskzMJKZk+TyklnJJmcmZMw8kklMhPJDTT
CzkOGZwzk8J8ykkuShzJzJDTMoUnJmZw0kzJySwlJMzhSTkyFkyXJJTJLM5MzwzkmTwnkzPyZTJp
w5OTJIVDJnhOZnhPk85JnlIUkslIXJ4Zz5IehJmQpkySmBKZOQ5OZ4ZKcnkNJPJMOeFkpSchskJ5
OGZKTwnPCc8lklJmTSTCZhSYWZzChSHOZSTn5C5DOZOZkmhmZNM5PmFIc5Jh5CZzJnwlkJPhNJMz
yeEklwhSWeZM0klJTJMwkwphyTPk5kszOTYSbDCwnOQmyTMocykKUhKHkmZPDhknknyFk8mZLmSe
Q0kmTkk+SfM5zlOTnIU5pJnQk+TOwzyELMOThM5wkswlJPyeGwzKEpmckk5hJZJmTnknhPCc5ySe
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
ZkuZJ5DZJZpJPknkJJnOU5NOSnNkzoSfJk5DPIQsw5Oc5wkswlJJ5IeEsMyhKZnJJ5hJZJmTJmSe
E8Jyzkz5PJhzJmYZPCc4c84dDkpMOQnDJMyFhJSknJLwuWQLpJnkpOGZkmFnD+GhyFmQ4cyGcnww
uTkmkpkpycyQzMkyTOSFmfPJPJDmWQzMyTJpJkKhMmmZQzmhycyWScyZPIbybybOHhknwlMkzQk+
ZzDYcyE2GcmZQy4ZnnOZOkMsyTyHDMmZJJpIebJ5CXkk5OThJKE4eHMyk8k6GHCWQ8JnkzMk5yQp
KZKHJlJSZlJJQmZMhZyZKaQzJlk5mZh5JDTIcMpkuQuZmmEzJmckk5JCzPJ8OYUmUzDOZySczMzP
JZKSkmFkmUk5kyGsDNIeUnlMzM4eSeEnJnDpJ4T8nJKZhwnJIVJh5kgAAADrf//4WYgFkUz0svTV
9SP1nvZD9w73/uauYQ5Xz/OqP5hwCoHPAAJKGSSmQ2Z5TJ5k5mTJOQzDSQ80OZIhyZpJ5yFMyHJM
yeQ05kykhcynIWSZhhJTMnyeUks0yZnJmTMPJJJTITpIaaYWchwzOEnIeEzmUklyUOZ5khoSZQpM
kzM4aTmTSSwlJMzhSTkyHJkuSSmSWZpMzwzkmTMJ5Mz+ZTJpw5OTJIVDJnhOZnk+TzkmeZCkJYSk
Lk8znyQ9CTMhSSSSUwJTJycnzwyU5PIaSeSYc8LJSnw3hPJwzJhMkJzwnPJZJSZk0kwmYZDCwzmF
CkOc6SafkLkM5kmSZIaGZk0+fmFhzkmHkJnMmfNSH8JpJmeQ8JJLhCks856SSkpkmYSYZhyTPk5k
szOTYSbDCwnOQksJMyhzLC0hoeSZkPDhkmZJ8hZP5kuZJ5DSSZOST5J8+c5Tk5yFJhMkM6EnyZ2G
eQlTDkOEzmQkswlJPyeGwzoSmZySTmEnJMzzyToTwnOcknkIeTDlJmU5sJzhzk4eHJSYaQ2ZOcsM
pSTkhSSFJOQOUkzZKThnyYWcJzIaEyFmQ5pzOT5lyHJDkySUmTmZTySmZ5CzOZMknkhyS4ZmUzJp
JkLCZOZmGc4cnMlkmmTJ5DSSQmSSEycPOT0JTJzQkmSZkkNhMyE2GeeUMuHnkzJkOhDLMk8hzMny
SaSHhOEPISnJJ5ycORCcPDmSUh5CSUMJhLIbJ+TPJOckKTMlDkykpMynKH5kOckkw0hmTOeZmZ5w
0yHDMwnkPMzTDmc+ZJckLDMwnMOYUmU8MszTJzMzM5IchkKSZZmUk5kyGsDNIZlCHJmZmcPnzNJn
DKSeE5kIckpmaeTKkzzJJSGSShkkpkNmeUyeZOZkyTkMw0kPNDmSIcmaSechTMhyTMnkNOZMpIXM
pyFkmYYSUzJ8nlJLNMmZyZkzDySSUyE6SGmmFnIcMzhJyHhM5lJJclDmeZIaEmUKTJMzOGk5k0ks
JSTM4Uk5MhyZLkkpklmaTM8M5JkzCeTM/mUyacOTkySFQyZ4TmZ5Pk85JnmQpCWEpC5PM58kPQkz
IUkkklMCUycnJ88MlOTyGknkmHPCyUp8N4TycMyYTJCc8JzyWSUmZNJMJmGQwsM5hQpDnOkmn5C5
DOZJkmSGhmZNPn5hYc5Jh5CZzJnzUh/CaSZnkPCSS4QpLPOekkpKZJmEmGYckz5OZLMzk2EmwwsJ
zkJLCTMocywtIaHkmZDw4ZJmSfIWT+ZLmSeQ0kmTkk+SfPnOU5OchSYTJDOhJ8mdhnkJUw5DhM5k
JLMJST8nhsM6Epmckk5hJyTM88k6E8JznJJ5CHkw5SZlObCc4c5OHhyUmGkNmTnLDKUk5IUkhSTk
DlJM2Sk4Z8mFnCcyGhMhZkOaczk+ZchyQ5MklJk5mU8kpmeQszmTJJ5IckuGZlMyaSZCwmTmZhnO
HJzJZJpkyeQ0kkJkkhMnDzk9CUyc0JJkmZJDYTMhNhnnlDLh55MyZDoQyzJPIczJ8kmkh4ThDyEp
ySecnDkQnDw5klIeQklDCYSyGyfkzyTnJCkzJQ5MpKTMpyh+ZDnJJMNIZkznmZmecNMhwzMJ5DzM
0w5nPmSXJCwzMJzDmFJlPDLM0yczMzOSHIZCkmWZlJOZMhrAzSGZQhyZmZnD58zSZwyknhOZCHJK
ZmnkypM8ySUhkkoZJKZDZnlMnmTmZMk5DMNJDzQ5kiHJmknnIUzIckzJ5DTmTKSFzKchZJmGElMy
fJ5SSzTJmAAAAKvJ//hZiAaYTPUe9NH0sfS/9Pr1YfXz5q7LDOHP46s3pG/3AdOACTw8ySUyE8kN
NDCzkOGZwzk8J8ykhLkocycyQ0zKFJyZmcNJMycksJSTM4Uk5MhZMnkkpklmcmZ4ZpJk8J5Mw/Jl
MmnDk5MkhUMmeE5mZhPk85JnlIUkslIXJ4Sc+SHoTmQp8kpgSmTkOTmThkpyeQ0k8kw54WEpk5CW
SE8nDMlPhOeE54SySkzJpJhMykwszmFCkOZMpJz8hcmcyczJNDMyaZyfMKQ5yTDyTOZM8hOQk+E0
kzPJ0JJLhCks8MmaSSkpkmU8KYckz5OZLJM5PCTYYWE5yE2SZlDmZDKQlDyTMnhwyTyTyQsnkzJc
yTyGkkpOST5J8k5zlOTnIU5pJnQk+TPhnkJZhycOc4SWYSkn5PDYZNCUzOSScwkskzJzMk8J4TnO
ST5DyYcpMzMnhOcOcnDoclJhpCWGSZywkpSTklmFJLIFlJM2Sk4ZmSYWcPMhoTIWZDhpwzk+YXIc
kOSmSnJzMzMkpJnJCzPkySeSHJLhmZmZNJMhYTJpmYZzQ5OZLJOZMnkNMkNOSUnDw5PhKZOaEkzM
ySGw5kJsM8zKGXDM8mcydIZZknkOZkzJJNJDwnCeQlOSTk5OEkiE4eHMyk8k6GHCWQ2EzyZmSc5I
UlMlDkykpMykyhzmQs5MlNIZkyzzMzPMhpkOGUwlyFzM0wmZzOSSckhYZ4T4cwpMp4ZzNMnMzMzk
lkKSkmWSZSTmTIawM0hmUhyZmZnDyfDOTOHSTwn5DklMw4eSQqTDzJJSZOhk6ZDzMzMnJk5mcksm
YaSHmhzJQ5M5J5yFMyHJMz5DTJkykhckKeFk+YSUzJ8nlJLOSTM5MyeHmSSmQnkhpoYWchwzOGcn
hPmUkJclDmTmSGmZQpOTMzhpJmTklhKSZnCknJkLJk8klMkszkzPDNJMnhPJmH5Mpk04cnJkkKhk
zwnMzMJ8nnJM8pCklkpC5PCTnyQ9CcyFPklMCUychycycMlOTyGknkmHPCwlMnISyQnk4Zkp8Jzw
nPCWSUmZNJMJmUmFmcwoUhzJlJOfkLkzmTmZJoZmTTOT5hSHOSYeSZzJnkJyEnwmkmZ5OhJJcIUl
nhkzSSUlMkynhTDkmfJzJZJnJ4SbDCwnOQmyTMoczIZSEoeSZk8OGSeSeSFk8mZLmSeQ0klJySfJ
PknOcpyc5CnNJM6EnyZ8M8hLMOThznCSzCUk/J4bDJoSmZySTmElkmZOZknhPCc5ySfIeTDlJmZk
8Jzhzk4dDkpMNISwyTOWElKSckswpJZAspJmyUnDMyTCzh5kNCZCzIcNOGcnzC5DkhyUyU5OZmZk
lJM5IWZ8mSTyQ5JcMzMzJpJkLCZNMzDOaHJzJZJzJk8hpkhpySk4eHJ8JTJzQkmZmSQ2HMhNhnmZ
Qy4ZnkzmTpDLMk8hzMmZJJpIeE4TyEpyScnJwkkQnDw5mUnknQw4SyGwmeTMyTnJCkpkocmUlJmU
mUOcyFnJkppDMmWeZmZ5kNMhwymEuQuZmmEzOZySTkkLDPCfDmFJlPDOZpk5mZmckshSUkyyTKSc
yZDWBmkMykOTMzM4eT4ZyZw6SeE/IckpmHDySFSYeZJKTJ0MnTIeZmZk5MnMzklkzDSQ80OZKHJn
JPOQpmQ5JmfIaZMmUkLkhTwsnzCSmZPk8pJZySZnJmTw8ySUyE8kNNDCzkOGZwzk8J8ykhLkocyc
yQ0zKFJyZmcNJMycksJSTM4Uk5MhZMnkkpklmckAAAAAhuf/+FmIB59M9o/12/VP9O/0uvSz9Nnm
rnoMvdVLphecb+6h78AAzSTJ4TyZhnkzMmhw5OSkwqGTPCczMwnyHnJM8pLJZKQpk8JOfJD0JMyU
+ZcJTJyHJMycMlOTyGknmYc8OEzJyE5ITycMyU+TnhOeEskpMyaSYcyzCzOYUKQ5kMyTh+QuTOZ5
5JoZmTSSZPmFIfkmeSZzJnkJyEnwkpJmeTpMlwlJZOGSSUklJTJMp4Uw8mfJkyWSZyeEmwwsJzkJ
skzChyTIZSEoeSZzYc58k8kOEkyZhPMk8hsks0knyTyEkznKcnOQpzZM6EnyZOQk8hCzDk5znCSz
CUknkh4ThklCUzOST8JLJMyZMyTwnhOc5M+TzhykzMMnhOcOecOhyUmGkJwyTMhYSUpJyS8LlkC6
SZ5KThmZJhZw/hochZkOHMhnJzDC5OSaSmSnJzMMzJMkzkhZnzyTyQ5lwzMyTJpJkLCZNMyhnNDk
5ksk5kyeQ3k3k2cPDJPhKZJmhJPM5hsOZCbDOTMwy4ZnnOZOkMsyTyHDMmZJJpIebJ5CXkk5OThJ
KE4eHMyk8k6GHCWQ8JnJMzJOckKSmShyZSUmZSSUJmTIc5MlNIZkyyczMMPJIaZDhlMJchczNMJm
TM5JJySFmeT4cwpMzMM5nJJzMzM8lkpKSYWSZSTmTIawM0h5SeUzMzh5J4STJnDpJ4T8nJKZhwnJ
IVJh5kksydDJ0yHmZhmTkyczPJZPDTDzhzIUOTOSechTpDkmZ8hpkyZSQuSFPCyfKElMyfJmFITn
JJmcnk8PySUyE8kOTDCzkOeWGcnhPmUkJclDmTmYaZlCk5MzOGkmZOScJSTM4UnzlkyeSTMk5hyZ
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
5maZlCk8zM4aSZk5JwlJMzhSfOWTJ5JMyTmHOZcM0kyeE8mYZ5MySacOTkpwqGc8JzMzCeSHnMzy
kslkpDMJ4Sc+SHoSZynzLhKZOQ5JmThkpyeQ2TzMOeHCZk5CckJ5OZym4TnhOZhCySkzJpJnyyhZ
nMKFIcyGZJMPyFyU5nnkmhmZNJJhPmFIfkmeSZzJmZCchJ8JKSZnk6TJcIUnJwyScklJTJMp4Uzk
mfJkyWSZyeEmwwsJzkJskzChzMhlISh5JnNhzJ8k8kOEkySYTzJPIbJLNJJ8k8hJM5kpyaclObJn
Qk+TJyEnkIWYcnPzhJZhKSTkkPCZDMoSlM5JPwkskzJkzJPCeE5zkz5POHKTMwyeE5w55zoclJhy
E4ZJmQsJKUk5l4XLIHpJJ5KThmZJhZw/hochZkOHMhnJzDC5DklSUyU5OZIZmSZJnJCzPnmeSaYW
QzMyTJpJkLOTTMpnOHJzJZJzJk8hvJvJs4eGSfCUyTNDOZnMNhzITYZyZmGXDM85zJ0hlmSeQ4Zk
zJJNJDzZNkJeSTk4AAAA927/+FmIDqBMCmcJxAj5CAoG/AXRBI/mroUNAdSDpD+WgBghxAACITh4
czKTyToYcJZDYTPJmZJzkhSUyUOTKSkzKSShMyZDnJkppDMmWTmZmHmQ0yHDKYS5C5maYTM5nJJO
SQsM8J8OYUmUzDOZzJzMzM8lkKSkmWSZSTmTIawM0hmUnmZmZw8k8JOTOHSTwn5DklMw4eSQqTDz
JJSZOhk6ZDzMzMnJk5mcksnhph5ocyUOTOSechTpDkmZ8hpkyZSQuSFPCyfMJKZk+TMKSc5JMzkz
J4eZJKZCeSHOGFnIczLDOTwnzKSEuShzJzMNMyhScmZnDSTMnJLCUkzOFJOTlkyeSSmSczkzLhmk
mTwnkzDPJlMmnDk5MkhUMmeE5mZhPkPOSZ5SFkslIXCeEnPkh6EmZKfJLhKZOQ5OZOGSnJ5DSTzM
OeHCZk5CWSE8nDMlPhOeE54SySkzJpJhMyzCzOYUKQ5kyknD8hcmczzyTQzMmmcnzCkPyTDyTOZM
8hOQk+E0kzPJ0kkuEKTk4ZJNJJSUyTKeFMOSZ8mTJZJnJsJNhhYTnITZJmUOZkMpCUPJM5sOGT5J
5Ick5MyXMk8hskpNJJ8k8hJznKcnOQpzZM6EnyZ8M8hCzDk5znCSzCUknknhsMyhKZnJJ5hJZJmT
mZJ4TwnOcknyHkw5SZmZPCc4c84dDkpMOQlhkmZLCSlJOSWYUyyB6SZslJwzMkws4ecNDkLMhw5k
M5PhhchyQ0lMlOTmYZmSZJnJCzPkySeSHMuGZmSZNJMhYTJpmUM5ocnMlknMmTyG8hvJLOHhyfCU
yc0JOZnJDYcyE2GcmZQy4ZnkzmTpDLMk8hwzJmSSaSHhLCeQl5JOTk4SSITh4czKTyToYcJZDYTP
JmZJzkhSUyUOTKSkzKSShMyZDnJkppDMmWTmZmHmQ0yHDKYS5C5maYTM5nJJOSQsM8J8OYUmUzDO
ZzJzMzM8lkKSkmWSZSTmTIawM0hmUnmZmZw8k8JOTOHSTwn5DklMw4eSQqTDzJJSZOhk6ZDzMzMn
Jk5mcksnhph5ocyUOTOSechTpDkmZ8hpkyZSQuSFPCyfMJKZk+TMKSc5JMzkzJ4eZJKZCeSHOGFn
IczLDOTwnzKSEuShzJzMNMyhScmZnDSTMnJLCUkzOFJOTlkyeSSmSczkzLhmkmTwnkzDPJlMmnDk
5MkhUMmeE5mZhPkPOSZ5SFkslIXCeEnPkh6EmZKfJLhKZOQ5OZOGSnJ5DSTzMOeHCZk5CWSE8nDM
lPhOeE54SySkzJpJhMyzCzOYUKQ5kyknD8hcmczzyTQzMmmcnzCkPyTDyTOZM8hOQk+E0kzPJ0kk
uEKTk4ZJNJJSUyTKeFMOSZ8mTJZJnJsJNhhYTnITZJmUOZkMpCUPJM5sOGT5J5Ick5MyXMk8hskp
NJJ8k8hJznKcnOQpzZM6EnyZ8M8hCzDk5znCSzCUknknhsMyhKZnJJ5hJZJmTmZJ4TwnOcknyHkw
5SZmZPCc4c84dDkpMOQlhkmZLCSlJOSWYUyyB6SZslJwzMkws4ecNDkLMhw5kM5PhhchyQ0lMlOT
mYZmSZJnJCzPkySeSHMuGZmSZNJMhYTJpmUM5ocnMlknMmTyG8hvJLOHhyfCUyc0JOZnJDYcyE2G
cmZQy4ZnkzmTpDLMk8hwzJmSSaSHhLCeQl5JOTk4SSITh4czKTyToYcJZDYTPJmZJzkhSUyUOTKS
kzKSShMyZDnJkppDMmWTmZmHmQ0yHDKYS5C5maYSAAAALj7/+FmID6dMC0ILCQqjChMJWgh7B3vm
rmANtdLjp2+VMA5B0EAJySTkkLM8nw5hSZmYZzOSTmZmZ5LJSUkwskyknMmQ1gZpDyk8zMzOHknh
JyZw6SeE/IckpmHCckhUmHmSSzJ0MnTIeZmGSTkyczPJZPDTDzhMyUOTOSechTpDkmZJyGmTJlJC
5JTwsnyhJTMnyZhSE5ySZnJ5PD8kmZCeSHJhhZyHPLDOTwmcykhLkocyczNMyhScmZnDSTMnJLCU
kzOFJ5OWTCeSTMk5nJmXDNJMnhPJmGeTKZNOHJyUmFQyZ4TmZmE+Q85meUhZLJSFMJ4Sc+SHoTnK
fMuEpk5DkmZOGSnJ5DSTzMOeHCZk5CWSE8nPlPhOeE54SySkzJpJnMsoWZzChSHMhlJOH5C5M5nn
kmhmZNJJk+YWH5JnkmcyZ5CchJ8JpJmeTpMlwhScJwySaSSkpkmU8KYckz5MmSyTOTYSbDLCc5Cb
JMwockyGUhKHkmc2HOfJPJDhJMmZLmSeQ2SWaST5J5CSZzlOTTkpzZM6EnyZOQzyELMOTnOcJLMJ
SSckh4SwzoSmZySeYSWSZkyZknhPCcs5M+Q8mHMmZhk8Jzhzzh0OSkw5CcMkzIWElKSckvC5ZA5S
TPJScMzJMLOH8NDkLMhw5kM5PmFyck0lMlOTmSGZkmSZyQsz55J5IckshmZkmTSTIVCZNMyhnNDk
5ksk5kyeQ3k3klnDwyT4SmSZoSfM5hsOZCbDJkzKGXDM85zJ0hlmSeQ4ZkzJJNJDzZPIS8knJycJ
JEJw8OZlnknQw4SyHhM8mZknOSFJTJQ5MpKTMpJKEzJkLOTJTSGZMsnMzMPMhpkLDKZLkLmZphMy
ZnJJOSQszyfDmFJmZhnM5JOZmZnkslJSTCyTKScyZDWBmkPKTzMzM4eSeEnJnDpJ4T8hySmYcJyS
FSYeZJLMnQydMh5mYZJOTJzM8lk8NMPOEzJQ5M5J5yFOkOSZknIaZMmUkLklPCyfKElMyfJmFITn
JJmcnk8PySZkJ5IcmGFnIc8sM5PCZzKSEuShzJzM0zKFJyZmcNJMycksJSTM4Unk5ZMJ5JMyTmcm
ZcM0kyeE8mYZ5Mpk04cnJSYVDJnhOZmYT5DzmZ5SFkslIUwnhJz5IehOcp8y4SmTkOSZk4ZKcnkN
JPMw54cJmTkJZITyc+U+E54TnhLJKTMmkmcyyhZnMKFIcyGUk4fkLkzmeeSaGZk0kmT5hYfkmeSZ
zJnkJyEnwmkmZ5OkyXCFJwnDJJpJKSmSZTwphyTPkyZLJM5NhJsMsJzkJskzChyTIZSEoeSZzYc5
8k8kOEkyZkuZJ5DZJZpJPknkJJnOU5NOSnNkzoSfJk5DPIQsw5Oc5wkswlJJySHhLDOhKZnJJ5hJ
ZJmTJmSeE8Jyzkz5DyYcyZmGTwnOHPOHQ5KTDkJwyTMhYSUpJyS8LlkDlJM8lJwzMkws4fw0OQsy
HDmQzk+YXJyTSUyU5OZIZmSZJnJCzPnknkhySyGZmSZNJMhUJk0zKGc0OTmSyTmTJ5DeTeSWcPDJ
PhKZJmhJ8zmGw5kJsMmTMoZcMzznMnSGWZJ5DhmTMkk0kPNk8hLyScnJwkkQnDw5mWeSdDDhLIeE
zyZmSc5IUlMlDkykpMykkoTMmQs5MlNIZkyyczMw8yGmQsMpkuQuZmmEzJmckk5JCzPJ8OYUmZmG
czkk5mZmeSyUlJMLJMpJzJkNYGaQ8pPMzMzh5J4ScmcOknhPyHJKQAAAACQF//hZiBD6TAsPC0UL
TQspCtcKWQmz5q6QDPPSW6yHkeAIAdYADkkKkw8ySUmToZOmQ8zMzJyZOZnJLJmGkh5ocyUOTOSe
chTMhyTMk5DTJkykhckp4WSeYSUzJ8nlJLOSTM5MyeHkkkpkJ5IaaYWchzM4ZyeEzmUkJclDmTmY
aZlCk5MzOGkmZOSWEpJmcKScmQsmE8klMksznM8M0kyZhPJmH5Mpk04cnJkkKhkzwnMzwnyeckzy
kKSWSkKZPCTnyQ9CcyU+SUwJTJyHJzJwyU5PIaSeSYc8OEzJyEskJ5OGZKfCc8JzwlklJmTSTCZl
JhYZzChSHMmUk5+QuQzmTmZIaGZk0zk+YWHOSYeQmcyZ5CchJ8JpJmeToSSXCFJZOGTNJJSUyTKe
FMOSZ8mTJZJnJsJNhhYTnITZJmUOZkMpCUPJM54cMk8k8kOTyZkuZJ5DSSUnJJ8k+EnOcpyc5CnN
JM6EnyZ8M8hLMOTnOcJLMJSSeSeGwzoSmZySTmElkmZOZknhPCc5ySfIeTDlJmZzwnOHOTh0OSkw
5CWGSZywkpSTklmFJLIHKSZslJwzyTCzh5kNCZCzIcOcM5PmFyHJDkpkpyczMzJKSZ5CzPkySeSH
JLhmZmZNJMhYTJpmYZzhycyWScyZPIaZIachKTh4cnwlMnNCSZmckNhMyE2GcmZQy4ZnkzmTpDLM
k8hzMmZJJpIeE4TyEpyScnJwkkQnDw5mUnknQw4SyGwmeTMyTnJCkpkocmUlJmUmUOcyFnJkppDM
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
hh5JDTIcMphLkLmZphMzmckk5JCzPJ8OYUmUzDOZySczMzPJZKSkmWSZSTmTIawM0h5SeUzMzh5J
4STJnDpJ5PyckpmHCckhZMPMklmToZOmQ8zMMknJk5mcksnQ0w80OZKHJnJPOQp0h5Mz5DmTJlCQ
uSFPCyfKElMyfJmFITnJJmcnk8PySUyE8kOTDCzkOZlhnJ4T5lJCXJQ5k5mGmZQpPMzOGkmZOScJ
STM4UnzlkyeSTMk5hyZlwzSTJ4fJmGeTKSTThyclOFQznhOZmYTyQ85meUlkslIUwnhJz5IehJmS
nzLhKZOQ5JmThkocnkNk8zDnhwmZOQnJCeTmZKfCc8JzMJZJSZk0kw5llCzOYUKQ5kMpJMPyFyZz
PPJNDMyaSTCfMKQ/JM8kzmTPITkJPhJSTM8nSZLhKTk4ZJOSSkpkmU8KYeTPkyZLJM5PCTYYWE5y
E2SZhQ5mQykJQ8kzmw5k+SeSHCSZJMJ4ZJ5DZJZpJPknkJJnMlOTnJTmyZ0JPkychJ5CFmHJznOE
lmEpJOSQ8JkMyhKUzkk/CSyTMmTMk8J4TnOTPk6cOUmZhk8JzhzznQ5KTDkJwyTMhYSUpJyS8Llk
C6SZ5KThmZJhZw/hochZk4cyGcnMMLkOSaSmSnJzMMzJMkzkhZnzzPM0y4ZmZJk0kyFkyaZlM5oc
nMlknMmTyG8m8mzh4ZJ8JTJM0M5mcw2HMk2GcmZhlwzPJnMnSGWZJ5DhmTMkk0kPNk8hLyScnJwk
lCcPDmZSeT0MOEsh4TOSZmQnOSFJTJQ5MpKTMKSShMyZDnJmmkPJlk5mYYeSQ0yHDKYS5C5maYTM
5nJJOSQszyfDmFJlMwzmcknMzMzyWSkpJlkmUk5kyGsDNIeUnlMzM4eSeEkyZw6SeT8nJKZhwnJI
WTDzJJZk6GTpkPMzDJJyZOZnJLJ0NMPNDmShyZyTzkKdIeTM+Q5kyZQkLkhTwsnyhJTMnyZhSE5y
SZnJ5PD8klMhPJDkwws5DmZYZyeE+ZSQlyUOZOZhpmUKTzMzhpJmTknCUkzOFJ85ZMnkkzJOYcmZ
cM0kyeHyZhnkykk04cnJThUM54TmZmE8kPOZnlJZLJSFMJ4Sc+SHoSZkp8y4SmTkOSZk4ZKHJ5DZ
PMw54cJmTkJyQnk5mSnwnPCczCWSUmZNJMOZZQszmFCkOZDKSTD8hcmczzyTQzMmkkwnzCkPyTPJ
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
zDJkySeSGmXDMymZNJMhYTJAAAAAjzn/+FmIGMJM9ej2n/d9+Hz5mvrR/B7mru0Kkdh/qQd8QD2B
sEAEM5w5OZLJOZMnkN5N5JZw8OT4SmTmhnMzmGw5kJsM5MyhlwzPJnMnSGUmSeQ5mTMkk0kPJZPI
S8knJycJJEJw8OZlJ5J0MOEshsJnkzMk5yQpKZKHJlJSZlJJQ5kyFnJkppDMmWTmZmHkkNMhYZTC
XIXMzTCZnM5JJySFmeT4cwpMpmGczmTmZmZ5LJSUkyyTKScyZDWBmkMyk8zMzOHknhJyZw6SeE/I
ckpmHDySFSYeZJKTJ0MmUyHmZmZOTJzM5JZPDTDzQ5kocmck85CnkOSZnyGmTJlJC5JTwsk8oSUz
J8mYUk5ySZnJ5PD5JJTITyQ5wws5DmZYZyeEzmUkJclDmeZhpmUKTzMzhpJmTklhKSZnCk8nLJk8
klMk5hzmXDNJMnhPJmGeTKZNOHJyZJCoZM8JzMzCfJ5zM8pCklkpCmE8JOfJD0JMyU+ZcJTJyHJM
ycMlOTyGknmYc8OEzJyE5ITycMyU+E54TnhLJKTMmkmHMswszmFCkOZMpJw/IXJnM88k0MzJpnJ8
wpD8kw8kzmTPITkJPhNJMzydJJLhCk5OGSTSSUlMkynhTDkmfJkyWSZybCTYYWE5yE2SZhQ5mQyk
JQ8kznhzJ8k8kOScmZLmSeQ2SUnJJ8k8hJznKcnOSnNkzoSfJnwzyELMOTnOcJLMJSSeSeGwzKEp
TOSTzCSyTMmTMk8J4TnOST5DyYcpMzDJ4TnDnnDoclJhyEsMkzJYSUpJyS8KZZA9JM8lJwzMkws4
ecNDkLMnDmQzk+GFyHJDSUyU5OZhmZJkmckLM+eSeSHMuGZmSZNJMhZMmmZQznDk5ksk5kyeQ3k3
klnDw5PhKZOaGczOYbDmQmwzkzKGXDM8mcydIZSZJ5DmZMySTSQ8lk8hLyScnJwkkQnDw5mUnknQ
w4SyGwmeTMyTnJCkpkocmUlJmUklDmTIWcmSmkMyZZOZmYeSQ0yFhlMJchczNMJmczkknJIWZ5Ph
zCkymYZzOZOZmZnkslJSTLJMpJzJkNYGaQzKTzMzM4eSeEnJnDpJ4T8hySmYcPJIVJh5kkpMnQyZ
TIeZmZk5MnMzklk8NMPNDmShyZyTzkKeQ5JmfIaZMmUkLklPCyTyhJTMnyZhSTnJJmcnk8PkklMh
PJDnDCzkOZlhnJ4TOZSQlyUOZ5mGmZQpPMzOGkmZOSWEpJmcKTycsmTySUyTmHOZcM0kyeE8mYZ5
Mpk04cnJkkKhkzwnMzMJ8nnMzykKSWSkKYTwk58kPQkzJT5lwlMnIckzJwyU5PIaSeZhzw4TMnIT
khPJwzJT4TnhOeEskpMyaSYcyzCzOYUKQ5kyknD8hcmczzyTQzMmmcnzCkPyTDyTOZM8hOQk+E0k
zPJ0kkuEKTk4ZJNJJSUyTKeFMOSZ8mTJZJnJsJNhhYTnITZJmFDmZDKQlDyTOeHMnyTyQ5JyZkuZ
J5DZJScknyTyEnOcpyc5Kc2TOhJ8mfDPIQsw5Oc5wkswlJJ5J4bDMoSlM5JPMJLJMyZMyTwnhOc5
JPkPJhykzMMnhOcOecOhyUmHISwyTMlhJSknJLwplkD0kzyUnDMyTCzh5w0OQsycOZDOT4YXIckN
JTJTk5mGZkmSZyQsz55J5Icy4ZmZJk0kyFkyaZlDOcOTmSyTmTJ5DeTeSWcPDk+Epk5oZzM5hsOZ
CbDOTMoZcMzyZzJ0hlJknkOZkzJJNJDgAAAAA1H/+FmIGcVM9NX1JvWi9kf3E/gE+RXmrqAMJ9Xj
ps+P8BchykAOQlOSTk5OEkiE4eHMyk8kmhhwlkNhM8mZknOSFJTJQ5MpKTMpMoc5kLOTJTSGZMsn
MzM84aZDhlMJch5maYTM5nMk8kLDPCfDmFJlPDLM0yczMzOSFkMlJMLJMpJzJkNYGaQzKQ5MzMzh
5PhnJnDpJ4T5IckpmcPJIVJnmSSkyTQyZTIeZmZk8yczOSWTMNJDzQ5kocmck85CmZDkmZJyGmTJ
lJC5lPCyTzCSmZPk8pJZzJmcmZMw8kklMhPJDTTCzkOZnDOTwmcykhLkoczzMNMyhSZJmZw0kzJy
SwlJMzhSTkyFkyeSSmSWZzmeGckyZhPJmH5Mpk04cnJkkKhkzwnMzwnyeckzykKSWSkMwnhJz5Ie
hJmSnMkpgSmTkOTmeGSnJ5DSTyTDnhwmZOQ2SE8nDMlPhOeE54SySkzJpJhMykwsM5hQpDmTKSaf
kLkM5k5mSGhmZNM5PmFh+SYeQmcyZ5CchJ8JpJmeToSSXCFJycMmaSSkpkmUzCmHJM+TJkskzk2E
mwwsJzkJskzChzMhSkJQ8kzJ4cMk8k8kOTyZkuZJ5DSSZOST5J8JOc5Tk5yFOaSZ0JPkz4Z5CWYc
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
""")
F2_FLAC = _b64fl.b64decode("""ZkxhQwAAACIJAAkAAAI0AALfBWIg8AABAmaEdQoS/hMAa82lfGXDXvSPBAAALg0AAABMYXZmNjIu
MTIuMTAyAQAAABUAAABlbmNvZGVyPUxhdmY2Mi4xMi4xMDKBACAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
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
MzDChhSScPMy8k2GaE4ZkOSThCnJJphzyfSQrCHyGZhDSHJOeTlC5lM8kzJMw8yQszJzPkoXDCzJ
DKEmchkpkhsh06Q3CUnDPMPCFJDQkKfM8oclAjJTCUkoSUJMkyk0JPn0KZEMk8JMkzIUPMMOTJSl
J0h8nMkPCUw+Qk5kyzLJSQqQkzJJOGTJQMOTMzJUkoWUlJmZJwwphzkykNJzPMpDSSZklJJhMlCc
s5nmWGckmeEnIchTCWhMzZPMMshzJOQnIYhJMzJycyklSQuZJMw8JkJyUJcJcyz4SaYTnDJhMmUC
U/JyTwmhnDJOSFMmSZIWSzksmkmMkLQnJk8JSE84SWSkkTNhmHkhkphhkNCcMlMnOUplSU5MpDOE
5Dknw6ZNDM8wIbH/+EYIEqdO+jD4X/as9R/zvfKN8ZPw0+a9j/BfqdOMEBfRGGO0+pSACSZkykJT
yBpJTOSfIdkySkk8hJThDpn4SzDhykJLkPMMzJ5n5Nkz5KSFwklITMyHwkslMyUhSk4UwlJPMMnJ
mfDJoZ4ckqQpJTCcksyhmUyacn8NMOZJwmSeGZcMp4XOfhCRkhpJJM4c6QnQnOZpMznCZScwk8wN
JzyZzheGZKYcmTChwlKHOFk5QyyZnhw5OHIecksznhTJycwnJJkkpJoQszPklkph0kkpmThwyZJy
GczykyzCFCmZwlISmBZMMzJLJQ8zkyUJnJJQnzMzzMsOUJlklJYZJnIaGFnDSGkykmoZzyZScMpC
Z8NMPNMKhnJYSeQyZJMnOQphlw04ZZCmHkzDMnITYUJKTyWSFyZOSSkPIbCHyZzyHSHQnAqQzhhw
zIcwKSnkNk8mkzhJ5JKHDIRCUyUhSwyknIRMnOSeHJhDzOHkzyhsKSUk5JoZKZDLJnkPmackPJkN
DPDCmFJJw8zLyTYZoThnDkk4QpySaYc8n0kKMIfIZmQ0hzOeTlC5hSTyTMkzDzkLMycz5MLhhZkh
lCTOQyUyTZDpNIaYEpOZ5h4QshoSFPmeUOSgRkphKSUkpOSZSaSfPoUMoZJ4SZJnCh5mHJkpmTyH
ycyQ8JTD8JOZMsyyZIVISZkknDJkoGGkzMyVJKFhQlJmZJoYUw5yZSGk5k5JSGyTMkpJMJSUJyw5
nmWGckmeEnIchcJaEzNk8wyyHMk5CaQxCZmZOTklJKkIXMkmYeTITkoS4S5lnwk0wnOGTJk6Ep+T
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
Q8hoTMzJknMyTSSmZMzDzkPNDTDmYUnwzmE5wpKEydAlPMnJPCcKcMnkhTJnSSyUnJSTQklJJShO
Sk80k84ZZoZQzkzDkwyUwocNCUhSUyc5Shhw5yZSFOHk5J8OhkNChnJkzJoTmcpJQ8hzwzknyGZJ
klMnkMpwlMzJwlJQ4cpCSmQ8wymTzOcmyYeSZIXDJSHMyZwk5MzJSFCk4UwlJPMyc5mcKZQzMLJL
JSSmE5JSUoZJTJzk54WYZMk4czwplMMpyFM5nhNkhpMkyw4dIZoZnM0mZzhyk5knmBp4ckzmQvCm
SmHJkoUKQlKGSkLJyhlJkzMKQ5OFk85JZmTwiGTk5QnJmZKScJSUzOSUkoYeSSUMyUhwsySyU5mZ
SYWYShQzOGk0ws4FMyTkocmcmShw5MwmczM8zKQ5QmWSUJYUkzk0KFJw0nJlJPDJh5MpMhSk5zDQ
ocnMLDJkpDPJnJ5OclMMpkLE//hGCBuYTg2TDGkLDAmEB9UGBgQgAinmIa7p3duD63gmMCwBB76W
ABcKYcmShmTJCchQkpPNyRzksklIZJDwkzJhzyWktDYRSZww4ZkOYFJQzJs+dJlmeSQocMhQJQkl
JSwyk2SJnlkmYcJhDJMmHhzyhsIk0k5JoYTJIYUkk8h8zT5c5LDMwwoYUmcPMynzYZoeFMhySZCF
CZJmYcufpIVhCkoQpmEOEMmZOhLKFzKfkmZJkhySQhSGZ5n5QrMLKYZQmTkMhTDDZOnSFShoeGZm
ByEpIaBIU+Z5QskQIyUyUJKEmEkkkhQmhJ8+hTiHJcMyTMhQOTDDkyUpSdJ8nMkOQlDDmQk5kpZl
myEUmZkknDJkoGHOZlJZ0LChpMykkwMKSHDJMyGksp/SGkkzJKEkwmQoTlhzPMsKcyYchkyGQhSQ
5Q5myeUKXDlJOQ8hoEzMMmTzpNSS5kzMMwmQnCYGmHPLLzNMJzhkMJkkwJQnMlmXNheFJ5IUyGSY
SFJKTkpOkmOSlCcmTkJQhJk4ZZpkTKzwuYZKYUMhwmQyUyc5SmVNOTKQpkJMhkkyYdDlQpTZSZk0
JMyZhCYeQ50z5uQtJMkpJJkhJnCGZn5LKFllhlMhyYYZkzM5ybJQ/phcMlITMwhnCTJKZmkiUnKY
SkmZhk4TMM4U6FPKmWSklMJyTIZgZJQyc5/hUocyThwkOQyQphlPCmc/JskOSSTDIcJpDNDpZTSZ
nLDlJkkJJkwOE4eaacLwpkphwmTDDIShhkKQsnKFLOfhYcJw4QyTJJzLPCJTZ5QnJJhhMk4QpMzO
TZKFLSZKGZMhwyGScJnM8py6ShTM4SkJQkCkmBmZJZKH/5ocOSTCZMJMMzMykLKcskoSwpJnIcDD
Jw0mkykmymnkyhMhmEmEzDQoeaYRQpyWGeQyZJMJJDkKYZaGmh3CmHJkoZkyQnIUJKTzckc5LJJS
GSQ8JMyYc8iuj//4dggcBmVLTg62Dc8MsQtfCeAIOgZyBJHmJJvceeUsAfgmH/tA5j7igAIaQihK
HChwwwhkwKEoUyVm06aWZ5JCgcDCFA4ZKEoWUidmJnlkmYcJhDJMJh4aeRCsInTOScMJhJDCkJJ5
PlKl5c5LAwyQwoYFCGHDzMp8rClQ8KSQySTIShyTMwsufplSEpKEKEmEOEKTMnQlkQjmRPyTDCTJ
DJJIQpCmeU70LlCymGUCZDhDCFMMNMpQ6SpQ0PCmSYHIShIcDCh8zZELJECCSUM0JMJMJJJJChND
Pn0InELJcMyTDIUDJMMOTJEpSWkpycMkOQlDAyZDOZKUlLNMjJmZJJkDJkoBQ4czKSM6EYRDSZlC
SYFChIHDJMyFQ2U30hUkkhQkKEkMOEKBOWFlPOylmTDkMkkMhChIcocpslyhS4cpJyGYQ0CYZhhz
/SamUzJmYZhMIchwNM55SXnpQmThkMJhJMCUOTJZlzYRNCk5JChhDJMJCklJzSdMxMlKE5KEyQmE
JJJkM5ocTKy0LJhkoYUMhwJkKEoUnOUplQ05yhChkJMhkkyYHQsqFKbKSmTQkwyYYQmGZCzoZ82w
tJMkoSSZISZwmZn5jKFllmUyGSYYYYTJMOcmzQv0wiYZKEJhmEM4SZNMppIlPImEoSZkhhMhJDDO
FOhS0syyUmhhMkmQwwMkoZOc/wqUOUkyHCQyQMJCmGU5Cmc/Jsw4SSTDIZCTCGaHSymmnyw5Qkkk
JJlPkw==
""")
F3_OGA = _b64fl.b64decode("""T2dnUwACAAAAAAAAAADLV2UUAAAAAGkb17IBM39GTEFDAQAAAWZMYUMAAAAiEgASAAAAAABKWAu4
AvAAAAAAAAAAAAAAAAAAAAAAAAAAAE9nZ1MAAAAAAAAAAAAAy1dlFAEAAABoKTtOATeEAAAzDQAA
AExhdmY2Mi4xMi4xMDIBAAAAGgAAAGVuY29kZXI9TGF2YzYyLjI4LjEwMiBmbGFjT2dnUwAAAMYA
AAAAAADLV2UUAgAAAEluDaRC//////8a//////8Z//////8h//////8U//////8d//////8c////
//8V//////8d//////8a//////8c//////8W//haiAA3TgAAAPoB8gLmA9UEvAWbBm7mpgkjhdkT
sheJb0HAyYLrAAZJYSSzDcklzKThKSFJZDyTMOZJM5MOZMkOmSaZLOcM+HyTJnmQsnyZIeZPMhZJ
OSScyZOTM5DMmHOcOch4ZOc8zPmGczOSdJJMKGTJLJJPMmycnwpPM54bh4ZTMkmSZJPCeTJykkzy
TzMwskzM8JeEykJPhJmHJYdDhNJPMpM+ZOUmc6SGeQzhMmSmSSkk85kmaE5JOdJM5JmhPk/JnOTm
ZNM5SZMlJk0kpyZMkzMkmUyZmTyQ/KFOeE/JM5CcnJJQ5JmTJKQkpJTDM+efJLJOcmHzJPJMzKE8
zMksJJZhuSS5lJwlJCksh5JmHMkmcmHMmSHTJNMlnOGfD5JkzzIWT5MkPMnmQsknJJOZMnJmchmT
DnOHOQ8MnOeZnzDOZnJOkkmFDJklkknmTZOT4Unmc8Nw8MpmSTJMknhPJk5SSZ5J5mYWSZmeEvCZ
SEnwkzDksOhwmknmUmfMnKTOdJDPIZwmTJTJJSSecyTNCcknOkmckzQnyfkznJzMmmcpMmSkyaSU
5MmSZmSTKZMzJ5IflCnPCfkmchOTkkockzJklISUkphmfPPklknOTD5knkmZlCeZmSWEksw3JJcy
k4SkhSWQ8kzDmSTOTDmTJDpkmmSznDPh8kyZ5kLJ8mSHmTzIWSTkknMmTkzOQzJhznDnIeGTnPMz
5hnMzknSSTChkySySTzJsnJ8KTzOeG4eGUzJJkmSTwnkycpJM8k8zMLJMzPCXhMpCT4SZhyWHQ4T
STzKTPmTlJnOkhnkM4TJkpkkpJPOZJmhOSTnSTOSZoT5PyZzk5mTTOUmTJSZNJKcmTJMzJJlMmZk
8kPyhTnhPyTOQnJySUOSZkySkJKSUwzPnnySyTnJh8yTyTMyhPMzJLCSWYbkkuZScJSQpLIeSZhz
JJnJhzJkh0yTTJZzhnw+SZM8yFk+TJDzJ5kLJJySTmTJyZnIZkw5zhzkPDJznmZ8wzmZyTpJJhQy
ZJZJJ5k2Tk+FJ5nPDcPDKZkkyTJJ4TyZOUkmeSeZmFkmZnhLwmUhJ8JMw5LDocJpJ5lJnzJykznS
QzyGcJkyUySUknnMkzQnJJzpJnJM0J8n5M5yczJpnKTJkpMmklOTJkmZkkymTMyeSH5Qpzwn5JnI
Tk5JKHJMyZJSElJKYZnzz5JZJzkw+ZJ5JmZQnmZklhJLMNySXMpOEpIUlkPJMw5kkzkw5kyQ6ZJp
ks5wz4fJMmeZCyfJkh5k8yFkk5JJzJk5MzkMyYc5w5yHhk5zzM+YZzM5J0kkwoZMkskk8ybJyfCk
8znhuHhlMySZJkk8J5MnKSTPJPMzCyTMzwl4TKQk+EmYclh0OE0k8ykz5k5SZzpIZ5DOEyZKZJKS
TzmSZoTkk50kzkmaE+T8mc5OZk0zlJkyUmTSSnJkyTMySZTJmZPJD8oU54T8kzkJycklDkmZMkpC
SklMMz558ksk5yYfMk8kzMoTzMySwklmG5JLmUnCUkKSyHkmYcySZyYcyZIdMk0yWc4Z8PkmTPMh
ZPkyQ8yeZCySckk5kycmZyGZMOc4c5Dwyc55mfMM5mck6SSYUMmSWSSeZNk5PhSeZzw3DwymZJMk
ySeE8mTlJJnknmZhZJmZ4S8JlISfCTMOSw6HCaSeZSZ8ycpM50kM8hnCZMlMklJJ5zJM0JySc6SZ
yTNCfJ+TOcnMyaZwAAAA7mT/+FqIATBOCLgIDwdZBpQFwgTmBAADEuaknSYT34Owx3nvIMC8w16A
BKTIaSU5MnJnkkymTMyeSHMmGTPCfkmVITzmSnkzmZSElJKYZnMmTOSWSc5w+ZJ5JmZQn5mSWEks
kJcknmUnCUkLLIeTmHyTnJhzJkh5kkzIWTOGfD5JkzzhZPkyQ8knhkLJJySTmTJ5mchmTDnOHNIe
GTnJzJPmGczOSdJnKcySySTzCGyTJnDJOZMzDcPDKZkznMnhPJkyUkmeSeZmFkkmZ4S8J2EnyTMO
Sw6EwmknJlJJ5MnKTOdJM+ZoTmSmSSkk85kmShOSTnST5JTQnyfkznJMzJpnKTJkpMhpJTkycmeS
TKZMzJ5IcyYZM8J+SZUhPOZKeTOZlISUkphmcyZM5JZJznD5knkmZlCfmZJYSSyQlySeZScJSQss
h5OYfJOcmHMmSHmSTMhZM4Z8PkmTPOFk+TJDySeGQsknJJOZMnmZyGZMOc4c0h4ZOcnMk+YZzM5J
0mcpzJLJJPMIbJMmcMk5kzMNw8MpmTOcyeE8mTJSSZ5J5mYWSSZnhLwnYSfJMw5LDoTCaScmUknk
ycpM50kz5mhOZKZJKSTzmSZKE5JOdJPklNCfJ+TOckzMmmcpMmSkyGklOTJyZ5JMpkzMnkhzJhkz
wn5JlSE85kp5M5mUhJSSmGZzJkzklknOcPmSeSZmUJ+ZklhJLJCXJJ5lJwlJCyyHk5h8k5yYcyZI
eZJMyFkzhnw+SZM84WT5MkPJJ4ZCySckk5kyeZnIZkw5zhzSHhk5ycyT5hnMzknSZynMkskk8whs
kyZwyTmTMw3DwymZM5zJ4TyZMlJJnknmZhZJJmeEvCdhJ8kzDksOhMJpJyZSSeTJykznSTPmaE5k
pkkpJPOZJkoTkk50k+SU0J8n5M5yTMyaZykyZKTIaSU5MnJnkkymTMyeSHMmGTPCfkmVITzmSnkz
mZSElJKYZnMmTOSWSc5w+ZJ5JmZQn5mSWEkskJcknmUnCUkLLIeTmHyTnJhzJkh5kkzIWTOGfD5J
kzzhZPkyQ8knhkLJJySTmTJ5mchmTDnOHNIeGTnJzJPmGczOSdJnKcySySTzCGyTJnDJOZMzDcPD
KZkznMnhPJkyUkmeSeZmFkkmZ4S8J2EnyTMOSw6EwmknJlJJ5MnKTOdJM+ZoTmSmSSkk85kmShOS
TnST5JTQnyfkznJMzJpnKTJkpMhpJTkycmeSTKZMzJ5IcyYZM8J+SZUhPOZKeTOZlISUkphmcyZM
5JZJznD5knkmZlCfmZJYSSyQlySeZScJSQssh5OYfJOcmHMmSHmSTMhZM4Z8PkmTPOFk+TJDySeG
QsknJJOZMnmZyGZMOc4c0h4ZOcnMk+YZzM5J0mcpzJLJJPMIbJMmcMk5kzMNw8MpmTOcyeE8mTJS
SZ5J5mYWSSZnhLwnYSfJMw5LDoTCaScmUknkycpM50kz5mhOZKZJKSTzmSZKE5JOdJPklNCfJ+TO
ckzMmmcpMmSkyGklOTJyZ5JMpkzMnkhzJhkzwn5JlSE85kp5M5mUhJSSmGZzJkzklknOcPmSeSZm
UJ+ZklhJLJCXJJ5lJwlJCyyHk5h8k5yYcyZIeZJMyFkzhnw+SZM84WT5MkPJJ4ZCySckk5kyeZnI
Zkw5zhzSHhk5ycyT5hnMzknSZynMkskk8whskyZwyTmTMw3DwymZM5zJ4TyZMlJJnknmZhZJJmeE
oAAAAFqr//haiAI5TvTk9L/0sPS49NT1BvVN9afmpWQk49svsQ+GjzQgs0MtABJPklKHJYdCYSUk
mTKSTMmTlJnOkn89JZkpkkpJDzmSZKE5JOHST5NNJ8n5M5yTMyckOFJkyUmQ0kpyUnJnyTpnMyeS
HMmGTDwnySZyE85kpsmczpCaSUwzOZMmSSSyTJzh8yTzLmUn5mSWEkpJCeSTwwpOEpIWXD5zD5nO
TDmTJDySSZJDhM4Z8PSTJnnCyfJSQ8knIZDkk5JJzJk8zOTpKHOcOaQ8MnDk5kk8kMyZnJOkzlOU
ksknzJskyZwyE5kzJDZDwymZM5z+E85MlJJnkmYSZhySTM8JeHsk+SUoclh0JhJSSZMpJMyZOUmc
6Sfz0lmSmSSkkPOZJkoTkk4dJPk00nyfkznJMzJyQ4UmTJSZDSSnJScmfJOmczJ5IcyYZMPCfJJn
ITzmSmyZzOkJpJTDM5kyZJJLJMnOHzJPMuZSfmZJYSSkkJ5JPDCk4SkhZcPnMPmc5MOZMkPJJJkk
OEzhnw9JMmecLJ8lJDySchkOSTkknMmTzM5Okoc5w5pDwycOTmSTyQzJmck6TOU5SSySfMmyTJnD
ITmTMkNkPDKZkznP4TzkyUkmeSZhJmHJJMzwl4eyT5JShyWHQmElJJkykkzJk5SZzpJ/PSWZKZJK
SQ85kmShOSTh0k+TTSfJ+TOckzMnJDhSZMlJkNJKclJyZ8k6ZzMnkhzJhkw8J8kmchPOZKbJnM6Q
mklMMzmTJkkkskyc4fMk8y5lJ+ZklhJKSQnkk8MKThKSFlw+cw+Zzkw5kyQ8kkmSQ4TOGfD0kyZ5
wsnyUkPJJyGQ5JOSScyZPMzk6ShznDmkPDJw5OZJPJDMmZyTpM5TlJLJJ8ybJMmcMhOZMyQ2Q8Mp
mTOc/hPOTJSSZ5JmEmYckkzPCXh7JPklKHJYdCYSUkmTKSTMmTlJnOkn89JZkpkkpJDzmSZKE5JO
HST5NNJ8n5M5yTMyckOFJkyUmQ0kpyUnJnyTpnMyeSHMmGTDwnySZyE85kpsmczpCaSUwzOZMmSS
SyTJzh8yTzLmUn5mSWEkpJCeSTwwpOEpIWXD5zD5nOTDmTJDySSZJDhM4Z8PSTJnnCyfJSQ8knIZ
Dkk5JJzJk8zOTpKHOcOaQ8MnDk5kk8kMyZnJOkzlOUksknzJskyZwyE5kzJDZDwymZM5z+E85MlJ
JnkmYSZhySTM8JeHsk+SUoclh0JhJSSZMpJMyZOUmc6Sfz0lmSmSSkkPOZJkoTkk4dJPk00nyfkz
nJMzJyQ4UmTJSZDSSnJScmfJOmczJ5IcyYZMPCfJJnITzmSmyZzOkJpJTDM5kyZJJLJMnOHzJPMu
ZSfmZJYSSkkJ5JPDCk4SkhZcPnMPmc5MOZMkPJJJkkOEzhnw9JMmecLJ8lJDySchkOSTkknMmTzM
5Okoc5w5pDwycOTmSTyQzJmck6TOU5SSySfMmyTJnDITmTMkNkPDKZkznP4TzkyUkmeSZhJmHJJM
zwl4eyT5JShyWHQmElJJkykkzJk5SZzpJ/PSWZKZJKSQ85kmShOSTh0k+TTSfJ+TOckzMnJDhSZM
lJkNJKclJyZ8k6ZzMnkhzJhkw8J8kmchPOZKbJnM6QmklMMzmTJkkkskyc4fMk8y5lJ+ZklhJKSQ
nkk8MKThKSFlw+cw+Zzkw5kyQ8kkmSQ4TOGfD0kyZ5wsnyUkPJJyGQ5JOSScyZPMzk6ShznDmgAA
APCV//haiAM+TgVyBkkHEgfOCHsJGQmkCh7mprUiR9Yzsh+Sn03g0wKygAc5OZnzDMmZyTpM5TmS
WSSeZNkmTOGScyZmGyHhlMyZzkk8J5MmSkkzyTMzMLJMzPCXh7CT4SZhyWHQ4TSTkykk8mTlJnOk
mfDOEyZKZJKSTzmSZKE5JOdJPk00J8n5M5yTMyaZykyZKTJpJTkycmZkkymczJ5IcyYZM8J+SZyE
85kp5M5mUhNJKYZnMmT5JZJznD5knmZmUJ5mZJYSSkkJcklzKThKSFJZDycw+Sc5MOZMkPMklMln
OGfD5JkzzhZPkyQ8knIZCySckk5kyeZnIZkw5zhzkPDJzk5mfMMyZnJOkzlOZJZJJ5k2SZM4ZJzJ
mYbIeGUzJnOSTwnkyZKSTPJMzMwskzM8JeHsJPhJmHJYdDhNJOTKSTyZOUmc6SZ8M4TJkpkkpJPO
ZJkoTkk50k+TTQnyfkznJMzJpnKTJkpMmklOTJyZmSTKZzMnkhzJhkzwn5JnITzmSnkzmZSE0kph
mcyZPklknOcPmSeZmZQnmZklhJKSQlySXMpOEpIUlkPJzD5Jzkw5kyQ8ySUyWc4Z8PkmTPOFk+TJ
DySchkLJJySTmTJ5mchmTDnOHOQ8MnOTmZ8wzJmck6TOU5klkknmTZJkzhknMmZhsh4ZTMmc5JPC
eTJkpJM8kzMzCyTMzwl4ewk+EmYclh0OE0k5MpJPJk5SZzpJnwzhMmSmSSkk85kmShOSTnST5NNC
fJ+TOckzMmmcpMmSkyaSU5MnJmZJMpnMyeSHMmGTPCfkmchPOZKeTOZlITSSmGZzJk+SWSc5w+ZJ
5mZlCeZmSWEkpJCXJJcyk4SkhSWQ8nMPknOTDmTJDzJJTJZzhnw+SZM84WT5MkPJJyGQsknJJOZM
nmZyGZMOc4c5Dwyc5OZnzDMmZyTpM5TmSWSSeZNkmTOGScyZmGyHhlMyZzkk8J5MmSkkzyTMzMLJ
MzPCXh7CT4SZhyWHQ4TSTkykk8mTlJnOkmfDOEyZKZJKSTzmSZKE5JOdJPk00J8n5M5yTMyaZyky
ZKTJpJTkycmZkkymczJ5IcyYZM8J+SZyE85kp5M5mUhNJKYZnMmT5JZJznD5knmZmUJ5mZJYSSkk
JcklzKThKSFJZDycw+Sc5MOZMkPMklMlnOGfD5JkzzhZPkyQ8knIZCySckk5kyeZnIZkw5zhzkPD
Jzk5mfMMyZnJOkzlOZJZJJ5k2SZM4ZJzJmYbIeGUzJnOSTwnkyZKSTPJMzMwskzM8JeHsJPhJmHJ
YdDhNJOTKSTyZOUmc6SZ8M4TJkpkkpJPOZJkoTkk50k+TTQnyfkznJMzJpnKTJkpMmklOTJyZmST
KZzMnkhzJhkzwn5JnITzmSnkzmZSE0kphmcyZPklknOcPmSeZmZQnmZklhJKSQlySXMpOEpIUlkP
JzD5Jzkw5kyQ8ySUyWc4Z8PkmTPOFk+TJDySchkLJJySTmTJ5mchmTDnOHOQ8MnOTmZ8wzJmck6T
OU5klkknmTZJkzhknMmZhsh4ZTMmc5JPCeTJkpJM8kzMzCyTMzwl4ewk+EmYclh0OE0k5MpJPJk5
SZzpJnwzhMmSmSSkk85kmShOSTnST5NNCfJ+TOckzMmmcpMmSkyaSU5MnJmZJMpnMyeSHMmGTPCf
kmchPOZKeTOZlITSSmGZzJk+SWSc5w+ZJ5mZlCeZmSWEkpJCXJJAAAAAMaj/+FqIBCtOBCoDPgJL
AVUAW/9i/mj9c+alXyVZ2w+uZ4AfQkDYAvIABwlJCy4eTmHzOcmHMmSHkkkySFkzhnw+SZM84WT5
KSHkk5DIcknJJOZMnmZydJQ5zhzSHhk4cnMknkhmTM5J0mcpzJLJJ8ybJMmcMhOZMzDZDwymZM5z
PhPJkyUkmeSZhJmFkkmZ4S8PZJ8kyhyWHQmElJOTKSTMmTlJnOkn89CcyUySUknnMkyUJyScOkny
aaT5PyZzkmZk5IcKTJkpMhpJTkpOTPknTOZk8kOZMMmeE+STOQnnMlNkzmZSE0kphmcyZMySWSc5
w+ZJ5lzKE/MySwklJITySeYUnCUkLLh5OYfM5yYcyZIeSSTJIWTOGfD5JkzzhZPkpIeSTkMhySck
k5kyeZnJ0lDnOHNIeGThycySeSGZMzknSZynMksknzJskyZwyE5kzMNkPDKZkznM+E8mTJSSZ5Jm
EmYWSSZnhLw9knyTKHJYdCYSUk5MpJMyZOUmc6Sfz0JzJTJJSSecyTJQnJJw6SfJppPk/JnOSZmT
khwpMmSkyGklOSk5M+SdM5mTyQ5kwyZ4T5JM5CecyU2TOZlITSSmGZzJkzJJZJznD5knmXMoT8zJ
LCSUkhPJJ5hScJSQsuHk5h8znJhzJkh5JJMkhZM4Z8PkmTPOFk+Skh5JOQyHJJySTmTJ5mcnSUOc
4c0h4ZOHJzJJ5IZkzOSdJnKcySySfMmyTJnDITmTMw2Q8MpmTOcz4TyZMlJJnkmYSZhZJJmeEvD2
SfJMoclh0JhJSTkykkzJk5SZzpJ/PQnMlMklJJ5zJMlCcknDpJ8mmk+T8mc5JmZOSHCkyZKTIaSU
5KTkz5J0zmZPJDmTDJnhPkkzkJ5zJTZM5mUhNJKYZnMmTMklknOcPmSeZcyhPzMksJJSSE8knmFJ
wlJCy4eTmHzOcmHMmSHkkkySFkzhnw+SZM84WT5KSHkk5DIcknJJOZMnmZydJQ5zhzSHhk4cnMkn
khmTM5J0mcpzJLJJ8ybJMmcMhOZMzDZDwymZM5zPhPJkyUkmeSZhJmFkkmZ4S8PZJ8kyhyWHQmEl
JOTKSTMmTlJnOkn89CcyUySUknnMkyUJyScOknyaaT5PyZzkmZk5IcKTJkpMhpJTkpOTPknTOZk8
kOZMMmeE+STOQnnMlNkzmZSE0kphmcyZMySWSc5w+ZJ5lzKE/MySwklJITySeYUnCUkLLh5OYfM5
yYcyZIeSSTJIWTOGfD5JkzzhZPkpIeSTkMhySckk5kyeZnJ0lDnOHNIeGThycySeSGZMzknSZynM
ksknzJskyZwyE5kzMNkPDKZkznM+E8mTJSSZ5JmEmYWSSZnhLw9knyTKHJYdCYSUk5MpJMyZOUmc
6Sfz0JzJTJJSSecyTJQnJJw6SfJppPk/JnOSZmTkhwpMmSkyGklOSk5M+SdM5mTyQ5kwyZ4T5JM5
CecyU2TOZlITSSmGZzJkzJJZJznD5knmXMoT8zJLCSUkhPJJ5hScJSQsuHk5h8znJhzJkh5JJMkh
ZM4Z8PkmTPOFk+Skh5JOQyHJJySTmTJ5mcnSUOc4c0h4ZOHJzJJ5IZkzOSdJnKcySySfMmyTJnDI
TmTMw2Q8MpmTOcz4TyZMlJJnkmYSZhZJJmeEvD2SfJMoclh0JhJSTkykkzJk5SZzpJ/PQnMlMklJ
J5zJMlCcknDpJ8mmk+T8mc5JmZOSHCkyZKTIaSU5KTgAAAA+Jf/4WogFLE71PvWW9gH2gPcQ97L4
Y/kj5qR+JlPf+7DPd78dwMJDYQAEmUyZmTyQ5kwyZ4T8kypCecyU2TOZlISUkphmcyZM5JZJznD5
knmZmUJ+ZklhJLJCeSTzKThLIWXDycw+Sc5MOZMkPMkmSQsmcM+HpJkzzhZPkyQ8knIZCySckk5k
yeZnIeTDnOHNIeGThycyT5hnMzknSZynMkskk8whskyZwyE5kzMNw8MpmTOcyeE8mTJSSZ5JmZmF
kkmZ4S8J2SfJMw5LCaEwkpJyZSSeTJykznSTPnoTmSmSSkkPOZJkoTkk50k+TTQnyfkznJMzJpJy
kyZKTIaSU5KTkzySZTJmZPJDmTDJnhPyTKkJ5zJTZM5mUhJSSmGZzJkzklknOcPmSeZmZQn5mSWE
kskJ5JPMpOEshZcPJzD5Jzkw5kyQ8ySZJCyZwz4ekmTPOFk+TJDySchkLJJySTmTJ5mch5MOc4c0
h4ZOHJzJPmGczOSdJnKcySySTzCGyTJnDITmTMw3DwymZM5zJ4TyZMlJJnkmZmYWSSZnhLwnZJ8k
zDksJoTCSknJlJJ5MnKTOdJM+ehOZKZJKSQ85kmShOSTnST5NNCfJ+TOckzMmknKTJkpMhpJTkpO
TPJJlMmZk8kOZMMmeE/JMqQnnMlNkzmZSElJKYZnMmTOSWSc5w+ZJ5mZlCfmZJYSSyQnkk8yk4Sy
Flw8nMPknOTDmTJDzJJkkLJnDPh6SZM84WT5MkPJJyGQsknJJOZMnmZyHkw5zhzSHhk4cnMk+YZz
M5J0mcpzJLJJPMIbJMmcMhOZMzDcPDKZkznMnhPJkyUkmeSZmZhZJJmeEvCdknyTMOSwmhMJKScm
UknkycpM50kz56E5kpkkpJDzmSZKE5JOdJPk00J8n5M5yTMyaScpMmSkyGklOSk5M8kmUyZmTyQ5
kwyZ4T8kypCecyU2TOZlISUkphmcyZM5JZJznD5knmZmUJ+ZklhJLJCeSTzKThLIWXDycw+Sc5MO
ZMkPMkmSQsmcM+HpJkzzhZPkyQ8knIZCySckk5kyeZnIeTDnOHNIeGThycyT5hnMzknSZynMkskk
8whskyZwyE5kzMNw8MpmTOcyeE8mTJSSZ5JmZmFkkmZ4S8J2SfJMw5LCaEwkpJyZSSeTJykznSTP
noTmSmSSkkPOZJkoTkk50k+TTQnyfkznJMzJpJykyZKTIaSU5KTkzySZTJmZPJDmTDJnhPyTKkJ5
zJTZM5mUhJSSmGZzJkzklknOcPmSeZmZQn5mSWEkskJ5JPMpOEshZcPJzD5Jzkw5kyQ8ySZJCyZw
z4ekmTPOFk+TJDySchkLJJySTmTJ5mch5MOc4c0h4ZOHJzJPmGczOSdJnKcySySTzCGyTJnDITmT
Mw3DwymZM5zJ4TyZMlJJnkmZmYWSSZnhLwnZJ8kzDksJoTCSknJlJJ5MnKTOdJM+ehOZKZJKSQ85
kmShOSTnST5NNCfJ+TOckzMmknKTJkpMhpJTkpOTPJJlMmZk8kOZMMmeE/JMqQnnMlNkzmZSElJK
YZnMmTOSWSc5w+ZJ5mZlCfmZJYSSyQnkk8yk4SyFlw8nMPknOTDmTJDzJJkkLJnDPh6SZM84WT5M
kPJJyGQsknJJOZMnmZyHkw5zhzSHhk4cnMk+YZzM5J0mcpzJLJJPMIbJMmcMhOZMzDcPDKZkznMn
hPJkyUkmeSZmZhZJJmeEvCdknyTMOSwmAAAA6B3/+FqIBiVOCYwKCgpzCsgLCgs2C00LTeal5iNJ
2hu1N4qvMSCvQyWABJyZSZ8ycpM50kzyGcJkyUySUknnMkzQnJJzpJnJM0J8n5M5yTMyaZykyZKT
JpJTkyZJmZJMpkzMnkhzmFOeE/JMshPOZKeTOZlISUkphmcyZPklknOcPmSeSZmUJ5mZJYSSzCXJ
Jcyk4SkhSWQ8nMOZJM5MOZMkPMk0yWc4Z8PkmTPMhZPkyQ8yeZCySckk5kyeZnIZkw5zhzkPDJzn
mZ8wzmZyTpMmUMmSWSSeYTZJkzhknMmZhuHhlMyZzkk8J5MmSkkzyTzMwskzM8JeEywk+EmYclh0
OE0k5MpM+ZOUmc6SZ5DOEyZKZJKSTzmSZoTkk50kzkmaE+T8mc5JmZNM5SZMlJk0kpyZMkzMkmUy
ZmTyQ5zCnPCfkmWQnnMlPJnMykJKSUwzOZMnySyTnOHzJPJMzKE8zMksJJZhLkkuZScJSQpLIeTm
HMkmcmHMmSHmSaZLOcM+HyTJnmQsnyZIeZPMhZJOSScyZPMzkMyYc5w5yHhk5zzM+YZzM5J0mTKG
TJLJJPMJskyZwyTmTMw3DwymZM5ySeE8mTJSSZ5J5mYWSZmeEvCZYSfCTMOSw6HCaScmUmfMnKTO
dJM8hnCZMlMklJJ5zJM0JySc6SZyTNCfJ+TOckzMmmcpMmSkyaSU5MmSZmSTKZMzJ5Ic5hTnhPyT
LITzmSnkzmZSElJKYZnMmT5JZJznD5knkmZlCeZmSWEkswlySXMpOEpIUlkPJzDmSTOTDmTJDzJN
MlnOGfD5JkzzIWT5MkPMnmQsknJJOZMnmZyGZMOc4c5Dwyc55mfMM5mck6TJlDJklkknmE2SZM4Z
JzJmYbh4ZTMmc5JPCeTJkpJM8k8zMLJMzPCXhMsJPhJmHJYdDhNJOTKTPmTlJnOkmeQzhMmSmSSk
k85kmaE5JOdJM5JmhPk/JnOSZmTTOUmTJSZNJKcmTJMzJJlMmZk8kOcwpzwn5JlkJ5zJTyZzMpCS
klMMzmTJ8ksk5zh8yTyTMyhPMzJLCSWYS5JLmUnCUkKSyHk5hzJJnJhzJkh5kmmSznDPh8kyZ5kL
J8mSHmTzIWSTkknMmTzM5DMmHOcOch4ZOc8zPmGczOSdJkyhkySySTzCbJMmcMk5kzMNw8MpmTOc
knhPJkyUkmeSeZmFkmZnhLwmWEnwkzDksOhwmknJlJnzJykznSTPIZwmTJTJJSSecyTNCcknOkmc
kzQnyfkznJMzJpnKTJkpMmklOTJkmZkkymTMyeSHOYU54T8kyyE85kp5M5mUhJSSmGZzJk+SWSc5
w+ZJ5JmZQnmZklhJLMJcklzKThKSFJZDycw5kkzkw5kyQ8yTTJZzhnw+SZM8yFk+TJDzJ5kLJJyS
TmTJ5mchmTDnOHOQ8MnOeZnzDOZnJOkyZQyZJZJJ5hNkmTOGScyZmG4eGUzJnOSTwnkyZKSTPJPM
zCyTMzwl4TLCT4SZhyWHQ4TSTkykz5k5SZzpJnkM4TJkpkkpJPOZJmhOSTnSTOSZoT5PyZzkmZk0
zlJkyUmTSSnJkyTMySZTJmZPJDnMKc8J+SZZCecyU8mczKQkpJTDM5kyfJLJOc4fMk8kzMoTzMyS
wklmEuSS5lJwlJCksh5OYcySZyYcyZIeZJpks5wz4fJMmeZCyfJkh5k8yFkk5JJzJk8zOQzJhznD
nIeGTnPMz5hkAAAAQDT/+FqIByJO/pX9n/yt+8H63voE+Tb4dOamWyKp15+zz5SvPgCkgwsAEkyk
kmGGTJLJJPMmycnwpPM54bh4ZTMkmSSSTwnkycskzyfM8LJMzPCU4TKQkzhJmHJYdDhNJPMpM+ZO
UmcykhnkJOEyZKZJKSTzmSehOSTnSTOSZKEk5Ocmc5OUyaZykyZKcmklOTJkmZkkymTMyeYflKc8
J+SZyE5OSShyTMmSUhJSSmGZ8/5JZJzkwnmSckmZJQnmZklhksw3MlzKThKSFJZDyTMOZJM5MOZM
w6ZJuSznDPh8kyZ5JCyfJkh5k84Xk5MnMmTkwzkMyYc5wych4ZOc8zPmGczOSZSSTDDJklkknmTZ
OT4Unmc8Nw8MpmSTJJJJ4TyZOWSZ5PmeFkmZnhKcJlISZwkzDksOhwmknmUmfMnKTOZSQzyEnCZM
lMklJJ5zJPQnJJzpJnJMlCScnOTOcnKZNM5SZMlOTSSnJkyTMySZTJmZPMPylOeE/JM5CcnJJQ5J
mTJKQkpJTDM+f8ksk5yYTzJOSTMkoTzMySwyWYbmS5lJwlJCksh5JmHMkmcmHMmYdMk3JZzhnw+S
ZM8khZPkyQ8yecLycmTmTJyYZyGZMOc4ZOQ8MnOeZnzDOZnJMpJJhhkySySTzJsnJ8KTzOeG4eGU
zJJkkkk8J5MnLJM8nzPCyTMzwlOEykJM4SZhyWHQ4TSTzKTPmTlJnMpIZ5CThMmSmSSkk85knoTk
k50kzkmShJOTnJnOTlMmmcpMmSnJpJTkyZJmZJMpkzMnmH5SnPCfkmchOTkkockzJklISUkphmfP
+SWSc5MJ5knJJmSUJ5mZJYZLMNzJcyk4SkhSWQ8kzDmSTOTDmTMOmSbks5wz4fJMmeSQsnyZIeZP
OF5OTJzJk5MM5DMmHOcMnIeGTnPMz5hnMzkmUkkwwyZJZJJ5k2Tk+FJ5nPDcPDKZkkySSSeE8mTl
kmeT5nhZJmZ4SnCZSEmcJMw5LDocJpJ5lJnzJykzmUkM8hJwmTJTJJSSecyT0JySc6SZyTJQknJz
kznJymTTOUmTJTk0kpyZMkzMkmUyZmTzD8pTnhPyTOQnJySUOSZkySkJKSUwzPn/JLJOcmE8yTkk
zJKE8zMksMlmG5kuZScJSQpLIeSZhzJJnJhzJmHTJNyWc4Z8PkmTPJIWT5MkPMnnC8nJk5kycmGc
hmTDnOGTkPDJznmZ8wzmZyTKSSYYZMkskk8ybJyfCk8znhuHhlMySZJJJPCeTJyyTPJ8zwskzM8J
ThMpCTOEmYclh0OE0k8ykz5k5SZzKSGeQk4TJkpkkpJPOZJ6E5JOdJM5JkoSTk5yZzk5TJpnKTJk
pyaSU5MmSZmSTKZMzJ5h+Upzwn5JnITk5JKHJMyZJSElJKYZnz/klknOTCeZJySZklCeZmSWGSzD
cyXMpOEpIUlkPJMw5kkzkw5kzDpkm5LOcM+HyTJnkkLJ8mSHmTzheTkycyZOTDOQzJhznDJyHhk5
zzM+YZzM5JlJJMMMmSWSSeZNk5PhSeZzw3DwymZJMkkknhPJk5ZJnk+Z4WSZmeEpwmUhJnCTMOSw
6HCaSeZSZ8ycpM5lJDPIScJkyUySUknnMk9CcknOkmckyUJJyc5M5ycpk0zlJkyU5NJKcmTJMzJJ
lMmZk8w/KU54T8kzkJycklDkmZMkpCSklMMz5/ySyTnJhPMk5JMyShPMzJLDJZhuZLmUnCUkKSyH
kmQAAAD6dv/4WogID074QfkA+cr6ofuC/Gv9XP5R5qSUJe3fs7Ofd18YAMADagAHOTDmTJDzJJmQ
smcM+HpJkzzhZPkyQ8knIZCySckk5kyeZnIeTDnOHOQ8MnOTmSfMM5mck6TOU5klkknmENkmTOGQ
nMmZhuHhlMyZzmTwnkyZKSTPJPMzCySTM8JeE7CT5JmHJYTQmE0k5MpJPJk5SZzpJnzNCcyUySUk
h5zJMlCcknOknyaaE+T8mc5JmZNJOUmTJSZNJKcmTkzySZTJmZPJDmTDJnhPyTKkJ5zJTZM5mUhJ
SSmGZzJkzklknOcPmSeSZmUJ+ZklhJLJCXJJ5lJwlkLLIeTmHyTnJhzJkh5kkzIWTOGfD0kyZ5ws
nyZIeSTkMhZJOSScyZPMzkPJhznDnIeGTnJzJPmGczOSdJnKcySySTzCGyTJnDITmTMw3DwymZM5
zJ4TyZMlJJnknmZhZJJmeEvCdhJ8kzDksJoTCaScmUknkycpM50kz5mhOZKZJKSQ85kmShOSTnST
5NNCfJ+TOckzMmknKTJkpMmklOTJyZ5JMpkzMnkhzJhkzwn5JlSE85kpsmczKQkpJTDM5kyZySyT
nOHzJPJMzKE/MySwklkhLkk8yk4SyFlkPJzD5Jzkw5kyQ8ySZkLJnDPh6SZM84WT5MkPJJyGQskn
JJOZMnmZyHkw5zhzkPDJzk5knzDOZnJOkzlOZJZJJ5hDZJkzhkJzJmYbh4ZTMmc5k8J5MmSkkzyT
zMwskkzPCXhOwk+SZhyWE0JhNJOTKSTyZOUmc6SZ8zQnMlMklJIecyTJQnJJzpJ8mmhPk/JnOSZm
TSTlJkyUmTSSnJk5M8kmUyZmTyQ5kwyZ4T8kypCecyU2TOZlISUkphmcyZM5JZJznD5knkmZlCfm
ZJYSSyQlySeZScJZCyyHk5h8k5yYcyZIeZJMyFkzhnw9JMmecLJ8mSHkk5DIWSTkknMmTzM5DyYc
5w5yHhk5ycyT5hnMzknSZynMkskk8whskyZwyE5kzMNw8MpmTOcyeE8mTJSSZ5J5mYWSSZnhLwnY
SfJMw5LCaEwmknJlJJ5MnKTOdJM+ZoTmSmSSkkPOZJkoTkk50k+TTQnyfkznJMzJpJykyZKTJpJT
kycmeSTKZMzJ5IcyYZM8J+SZUhPOZKbJnMykJKSUwzOZMmcksk5zh8yTyTMyhPzMksJJZIS5JPMp
OEshZZDycw+Sc5MOZMkPMkmZCyZwz4ekmTPOFk+TJDySchkLJJySTmTJ5mch5MOc4c5Dwyc5OZJ8
wzmZyTpM5TmSWSSeYQ2SZM4ZCcyZmG4eGUzJnOZPCeTJkpJM8k8zMLJJMzwl4TsJPkmYclhNCYTS
Tkykk8mTlJnOkmfM0JzJTJJSSHnMkyUJySc6SfJpoT5PyZzkmZk0k5SZMlJk0kpyZOTPJJlMmZk8
kOZMMmeE/JMqQnnMlNkzmZSElJKYZnMmTOSWSc5w+ZJ5JmZQn5mSWEkskJcknmUnCWQssh5OYfJO
cmHMmSHmSTMhZM4Z8PSTJnnCyfJkh5JOQyFkk5JJzJk8zOQ8mHOcOch4ZOcnMk+YZzM5J0mcpzJL
JJPMIbJMmcMhOZMzDcPDKZkznMnhPJkyUkmeSeZmFkkmZ4S8J2EnyTMOSwmhMJpJyZSSeTJykznS
TPmaE5kpkkpJDzmSZKE5JOdJPk00J8n5M5yTMyaScpMmSkyaSU5MnJnkkymTMyeSGAAAACIu//ha
iAkITgtKC08LPgsYCt0KjAopCbDmpUIlF9xvr6+B3zVgwsMhAAc2E/JM5CcnJJQ5JmTJKQkpJTDM
+f8ksk5ySE8yTkkzJKEnMzJLCSRmG5kuZScJSQpLIeSZhzJJnJhzJmHck3JZzhnw+SZM8khZPkyQ
8yecLyc5OZMnJhnIZkw5zhk5DzPOeZnzDPmckykkmGGTISySTzJsnJ8KTzOeG4eGUzJJkkkk8J5M
nskzyfM8LkzM8JeBMpCTOEmYclh0OE0k8ykz5k5SZzKSEnkJOEyZKZJKSTzmSehOSTnSTOSZKEk5
MnJnOTlMmmcpMmSnJpJmSZMkzMkmUySZk8w/KU5sJ+SZyE5OSShyTMmSUhJSSmGZ8/5JZJzkkJ5k
nJJmSUJOZmSWEkjMNzJcyk4SkhSWQ8kzDmSTOTDmTMO5JuSznDPh8kyZ5JCyfJkh5k84Xk5ycyZO
TDOQzJhznDJyHmec8zPmGfM5JlJJMMMmQlkknmTZOT4Unmc8Nw8MpmSTJJJJ4TyZPZJnk+Z4XJmZ
4S8CZSEmcJMw5LDocJpJ5lJnzJykzmUkJPIScJkyUySUknnMk9CcknOkmckyUJJyZOTOcnKZNM5S
ZMlOTSTMkyZJmZJMpkkzJ5h+UpzYT8kzkJycklDkmZMkpCSklMMz5/ySyTnJITzJOSTMkoSczMks
JJGYbmS5lJwlJCksh5JmHMkmcmHMmYdyTclnOGfD5JkzySFk+TJDzJ5wvJzk5kycmGchmTDnOGTk
PM855mfMM+ZyTKSSYYZMhLJJPMmycnwpPM54bh4ZTMkmSSSTwnkyeyTPJ8zwuTMzwl4EykJM4SZh
yWHQ4TSTzKTPmTlJnMpISeQk4TJkpkkpJPOZJ6E5JOdJM5JkoSTkycmc5OUyaZykyZKcmkmZJkyT
MySZTJJmTzD8pTmwn5JnITk5JKHJMyZJSElJKYZnz/klknOSQnmSckmZJQk5mZJYSSMw3MlzKThK
SFJZDyTMOZJM5MOZMw7km5LOcM+HyTJnkkLJ8mSHmTzheTnJzJk5MM5DMmHOcMnIeZ5zzM+YZ8zk
mUkkwwyZCWSSeZNk5PhSeZzw3DwymZJMkkknhPJk9kmeT5nhcmZnhLwJlISZwkzDksOhwmknmUmf
MnKTOZSQk8hJwmTJTJJSSecyT0JySc6SZyTJQknJk5M5ycpk0zlJkyU5NJMyTJkmZkkymSTMnmH5
SnNhPyTOQnJySUOSZkySkJKSUwzPn/JLJOckhPMk5JMyShJzMySwkkZhuZLmUnCUkKSyHkmYcySZ
yYcyZh3JNyWc4Z8PkmTPJIWT5MkPMnnC8nOTmTJyYZyGZMOc4ZOQ8zznmZ8wz5nJMpJJhhkyEskk
8ybJyfCk8znhuHhlMySZJJJPCeTJ7JM8nzPC5MzPCXgTKQkzhJmHJYdDhNJPMpM+ZOUmcykhJ5CT
hMmSmSSkk85knoTkk50kzkmShJOTJyZzk5TJpnKTJkpyaSZkmTJMzJJlMkmZPMPylObCfkmchOTk
kockzJklISUkphmfP+SWSc5JCeZJySZklCTmZklhJIzDcyXMpOEpIUlkPJMw5kkzkw5kzDuSbks5
wz4fJMmeSQsnyZIeZPOF5OcnMmTkwzkMyYc5wych5nnPMz5hnzOSZSSTDDJkJZJJ5k2Tk+FJ5nPD
cPDKZkkySSSeE8mT2SZ5PmeFyZmeEvAmUhJnCTMOSw6HCaSeZSZ8ycAAAACV8f/4WogKAU75W/iW
9+H3O/al9iL1sfVU5qbAIWXW37hvkV89oLhC64AHSTPhnCZMlMklJJ5zJMlCcknOknyaaE+T8mc5
JmZNM5SZMlJk0kpyZMkzMkmUzmZPJDmTCkzwn5JnITzmSnkzmZSElJKYZnMmT5JZJznD5knmZmUJ
5mZJYSSkkJcklzKThKSFJZDycw+Sc5MOZMkPMklMlnOGfD5JkzzhZPkyQ8knIZCySckk5kyeZnIZ
kw5zhzkPDJznmZ8wzJmck6TOUOZJZJJ5k2SZM4ZJzJmYbh4ZTMmc5JPCeTJkpJM8kzMzCyTMzwl4
ewk+EmYclh0OE0k5MpJPJk5SZzpJnwzhMmSmSSkk85kmShOSTnST5NNCfJ+TOckzMmmcpMmSkyaS
U5MmSZmSTKZzMnkhzJhSZ4T8kzkJ5zJTyZzMpCSklMMzmTJ8ksk5zh8yTzMzKE8zMksJJSSEuSS5
lJwlJCksh5OYfJOcmHMmSHmSSmSznDPh8kyZ5wsnyZIeSTkMhZJOSScyZPMzkMyYc5w5yHhk5zzM
+YZkzOSdJnKHMkskk8ybJMmcMk5kzMNw8MpmTOcknhPJkyUkmeSZmZhZJmZ4S8PYSfCTMOSw6HCa
ScmUknkycpM50kz4ZwmTJTJJSSecyTJQnJJzpJ8mmhPk/JnOSZmTTOUmTJSZNJKcmTJMzJJlM5mT
yQ5kwpM8J+SZyE85kp5M5mUhJSSmGZzJk+SWSc5w+ZJ5mZlCeZmSWEkpJCXJJcyk4SkhSWQ8nMPk
nOTDmTJDzJJTJZzhnw+SZM84WT5MkPJJyGQsknJJOZMnmZyGZMOc4c5Dwyc55mfMMyZnJOkzlDmS
WSSeZNkmTOGScyZmG4eGUzJnOSTwnkyZKSTPJMzMwskzM8JeHsJPhJmHJYdDhNJOTKSTyZOUmc6S
Z8M4TJkpkkpJPOZJkoTkk50k+TTQnyfkznJMzJpnKTJkpMmklOTJkmZkkymczJ5IcyYUmeE/JM5C
ecyU8mczKQkpJTDM5kyfJLJOc4fMk8zMyhPMzJLCSUkhLkkuZScJSQpLIeTmHyTnJhzJkh5kkpks
5wz4fJMmecLJ8mSHkk5DIWSTkknMmTzM5DMmHOcOch4ZOc8zPmGZMzknSZyhzJLJJPMmyTJnDJOZ
MzDcPDKZkznJJ4TyZMlJJnkmZmYWSZmeEvD2EnwkzDksOhwmknJlJJ5MnKTOdJM+GcJkyUySUknn
MkyUJySc6SfJpoT5PyZzkmZk0zlJkyUmTSSnJkyTMySZTOZk8kOZMKTPCfkmchPOZKeTOZlISUkp
hmcyZPklknOcPmSeZmZQnmZklhJKSQlySXMpOEpIUlkPJzD5Jzkw5kyQ8ySUyWc4Z8PkmTPOFk+T
JDySchkLJJySTmTJ5mchmTDnOHOQ8MnOeZnzDMmZyTpM5Q5klkknmTZJkzhknMmZhuHhlMyZzkk8
J5MmSkkzyTMzMLJMzPCXh7CT4SZhyWHQ4TSTkykk8mTlJnOkmfDOEyZKZJKSTzmSZKE5JOdJPk00
J8n5M5yTMyaZykyZKTJpJTkyZJmZJMpnMyeSHMmFJnhPyTOQnnMlPJnMykJKSUwzOZMnySyTnOHz
JPMzMoTzMySwklJIS5JLmUnCUkKSyHk5h8k5yYcyZIeZJKZLOcM+HyTJnnCyfJkh5JOQyFkk5JJz
Jk8zOQzJhznDnIeGTnPMz5hmTM5J0mcocySgAAAAWehPZ2dTAAAAjAEAAAAAAMtXZRQDAAAAFjN8
1EL//////xz//////xj//////x3//////x///////xP//////xj//////xn//////x3//////xr/
/////xf//////xf/+FqICwZO/S/+JP8cABYBEAIIAvwD6ualgCRN3Iuwv38/OkDPQwgAEwmyTJnD
ITmTMw3DwymZM5zJ4TyZMlJJnkmYZmFkkmZ4S8J2SfJMw5LDoTCaScmUkmZMnKTOdJM+ehOZKZJK
STzmSZKE5JOdJPk00J8n5M5yTMyaScpMmSkyGklOSk5M8kmUyZmTyQ5kwyZ4T5JMshPOZKbJnMyk
JKSUwzOZMmcksk5zh8yTzKZlCfmZJYSSyQnkk8yk4SkhZZDycw+Zzkw5kyQ8ySZJCyZwz4fJMmec
LJ8mSHkk5DIWSTkknMmTzM5DyYc5w5pDwycOTmSfMM5mck6TOU5klkk+YTZJkzhkJzJmYbh4ZTMm
c5k8J5MmSkkzyTMMzCySTM8JeE7JPkmYclh0JhNJOTKSTMmTlJnOkmfPQnMlMklJJ5zJMlCcknOk
nyaaE+T8mc5JmZNJOUmTJSZDSSnJScmeSTKZMzJ5IcyYZM8J8kmWQnnMlNkzmZSElJKYZnMmTOSW
Sc5w+ZJ5lMyhPzMksJJZITySeZScJSQssh5OYfM5yYcyZIeZJMkhZM4Z8PkmTPOFk+TJDySchkLJ
JySTmTJ5mch5MOc4c0h4ZOHJzJPmGczOSdJnKcySySfMJskyZwyE5kzMNw8MpmTOcyeE8mTJSSZ5
JmGZhZJJmeEvCdknyTMOSw6EwmknJlJJmTJykznSTPnoTmSmSSkk85kmShOSTnST5NNCfJ+TOckz
MmknKTJkpMhpJTkpOTPJJlMmZk8kOZMMmeE+STLITzmSmyZzMpCSklMMzmTJnJLJOc4fMk8ymZQn
5mSWEkskJ5JPMpOEpIWWQ8nMPmc5MOZMkPMkmSQsmcM+HyTJnnCyfJkh5JOQyFkk5JJzJk8zOQ8m
HOcOaQ8MnDk5knzDOZnJOkzlOZJZJPmE2SZM4ZCcyZmG4eGUzJnOZPCeTJkpJM8kzDMwskkzPCXh
OyT5JmHJYdCYTSTkykkzJk5SZzpJnz0JzJTJJSSecyTJQnJJzpJ8mmhPk/JnOSZmTSTlJkyUmQ0k
pyUnJnkkymTMyeSHMmGTPCfJJlkJ5zJTZM5mUhJSSmGZzJkzklknOcPmSeZTMoT8zJLCSWSE8knm
UnCUkLLIeTmHzOcmHMmSHmSTJIWTOGfD5JkzzhZPkyQ8knIZCySckk5kyeZnIeTDnOHNIeGThycy
T5hnMzknSZynMksknzCbJMmcMhOZMzDcPDKZkznMnhPJkyUkmeSZhmYWSSZnhLwnZJ8kzDksOhMJ
pJyZSSZkycpM50kz56E5kpkkpJPOZJkoTkk50k+TTQnyfkznJMzJpJykyZKTIaSU5KTkzySZTJmZ
PJDmTDJnhPkkyyE85kpsmczKQkpJTDM5kyZySyTnOHzJPMpmUJ+ZklhJLJCeSTzKThKSFlkPJzD5
nOTDmTJDzJJkkLJnDPh8kyZ5wsnyZIeSTkMhZJOSScyZPMzkPJhznDmkPDJw5OZJ8wzmZyTpM5Tm
SWST5hNkmTOGQnMmZhuHhlMyZzmTwnkyZKSTPJMwzMLJJMzwl4Tsk+SZhyWHQmE0k5MpJMyZOUmc
6SZ89CcyUySUknnMkyUJySc6SfJpoT5PyZzkmZk0k5SZMlJkNJKclJyZ5JMpkzMnkhzJhkzwnySZ
ZCecyU2TOZlISUkphmcyZM5JZJznD5knmUzKE/MySwklkhPJJ5lJwlJCyyHk5h8znJhzJkh5AAAA
AHY7//haiAwTTgo8CcgJQQipCAAHRwaBBa7mpJEmHd+Dsh947xzAuwNoAAQsmcM+HyTJnnCyfJkh
5JPDIWSTkknMmTzM5DyYc5w5pDzJzk5knzDOZnJOkzlOZJZJPmENkmTOGQnMmZhuHhlMyZzmTwnk
yZKSTPJPMzCySTM8JeE7CT5JmHJYdCYTSTkykk8mTlJnOkmfPQnMlMklJJ5zJMlCcknOknySmhPk
/JnOSZmTSTlJkyUmQ0kzkycmeSTKZMzJ5IcyYZM8J8kmVITzmSmyZzMpCSklMMzmTJnJLJOc4fMk
8kzMoT8zJLCSWSEuSTzKThKSFlkPJzD5Jzkw5kyQ8ySZJCyZwz4fJMmecLJ8mSHkk8MhZJOSScyZ
PMzkPJhznDmkPMnOTmSfMM5mck6TOU5klkk+YQ2SZM4ZCcyZmG4eGUzJnOZPCeTJkpJM8k8zMLJJ
Mzwl4TsJPkmYclh0JhNJOTKSTyZOUmc6SZ89CcyUySUknnMkyUJySc6SfJKaE+T8mc5JmZNJOUmT
JSZDSTOTJyZ5JMpkzMnkhzJhkzwnySZUhPOZKbJnMykJKSUwzOZMmcksk5zh8yTyTMyhPzMksJJZ
IS5JPMpOEpIWWQ8nMPknOTDmTJDzJJkkLJnDPh8kyZ5wsnyZIeSTwyFkk5JJzJk8zOQ8mHOcOaQ8
yc5OZJ8wzmZyTpM5TmSWST5hDZJkzhkJzJmYbh4ZTMmc5k8J5MmSkkzyTzMwskkzPCXhOwk+SZhy
WHQmE0k5MpJPJk5SZzpJnz0JzJTJJSSecyTJQnJJzpJ8kpoT5PyZzkmZk0k5SZMlJkNJM5MnJnkk
ymTMyeSHMmGTPCfJJlSE85kpsmczKQkpJTDM5kyZySyTnOHzJPJMzKE/MySwklkhLkk8yk4SkhZZ
Dycw+Sc5MOZMkPMkmSQsmcM+HyTJnnCyfJkh5JPDIWSTkknMmTzM5DyYc5w5pDzJzk5knzDOZnJO
kzlOZJZJPmENkmTOGQnMmZhuHhlMyZzmTwnkyZKSTPJPMzCySTM8JeE7CT5JmHJYdCYTSTkykk8m
TlJnOkmfPQnMlMklJJ5zJMlCcknOknySmhPk/JnOSZmTSTlJkyUmQ0kzkycmeSTKZMzJ5IcyYZM8
J8kmVITzmSmyZzMpCSklMMzmTJnJLJOc4fMk8kzMoT8zJLCSWSEuSTzKThKSFlkPJzD5Jzkw5kyQ
8ySZJCyZwz4fJMmecLJ8mSHkk8MhZJOSScyZPMzkPJhznDmkPMnOTmSfMM5mck6TOU5klkk+YQ2S
ZM4ZCcyZmG4eGUzJnOZPCeTJkpJM8k8zMLJJMzwl4TsJPkmYclh0JhNJOTKSTyZOUmc6SZ89CcyU
ySUknnMkyUJySc6SfJKaE+T8mc5JmZNJOUmTJSZDSTOTJyZ5JMpkzMnkhzJhkzwnySZUhPOZKbJn
MykJKSUwzOZMmcksk5zh8yTyTMyhPzMksJJZIS5JPMpOEpIWWQ8nMPknOTDmTJDzJJkkLJnDPh8k
yZ5wsnyZIeSTwyFkk5JJzJk8zOQ8mHOcOaQ8yc5OZJ8wzmZyTpM5TmSWST5hDZJkzhkJzJmYbh4Z
TMmc5k8J5MmSkkzyTzMwskkzPCXhOwk+SZhyWHQmE0k5MpJPJk5SZzpJnz0JzJTJJSSecyTJQnJJ
zpJ8kpoT5PyZzkmZk0k5SZMlJkNJM5MnJnkkymTMyeSHMmGTPCfJJlSEgAAAAC04//haiA0UTvXE
9WP1F/Tg9L30sPS59Nfmpd0jkdsHsM+Fj0KAxUL4gASh5M5mUhNJKYZnzz5JZJzkkPmSeSZmUJ5m
ZJYSSzDcklzKThKSFJZDyTMOZJM5MOZMw6ZJpks5wz4fJMmeZCyfJkh5k8yFyTkknMmTkwzkMyYc
5w5pDzJznmZ8wzmZyTpJJhQyZJZJJ5k2Tk+FJOZMzDZDwymZJMkySeE8mT0kmeSeZmFkmZnhLwmU
hJ8JMw5LDocJpJ5lJnzJykzmUkM8hnCZMlMklJJ5zJM0JySc6SZyTNCTyfkznJymTTOUmTJSZDST
OTJkmZkkymTMyeSH5Qpzwn5JnITk5JKHkzmZSE0kphmfPPklknOSQ+ZJ5JmZQnmZklhJLMNySXMp
OEpIUlkPJMw5kkzkw5kzDpkmmSznDPh8kyZ5kLJ8mSHmTzIXJOSScyZOTDOQzJhznDmkPMnOeZnz
DOZnJOkkmFDJklkknmTZOT4Uk5kzMNkPDKZkkyTJJ4TyZPSSZ5J5mYWSZmeEvCZSEnwkzDksOhwm
knmUmfMnKTOZSQzyGcJkyUySUknnMkzQnJJzpJnJM0JPJ+TOcnKZNM5SZMlJkNJM5MmSZmSTKZMz
J5IflCnPCfkmchOTkkoeTOZlITSSmGZ88+SWSc5JD5knkmZlCeZmSWEksw3JJcyk4SkhSWQ8kzDm
STOTDmTMOmSaZLOcM+HyTJnmQsnyZIeZPMhck5JJzJk5MM5DMmHOcOaQ8yc55mfMM5mck6SSYUMm
SWSSeZNk5PhSTmTMw2Q8MpmSTJMknhPJk9JJnknmZhZJmZ4S8JlISfCTMOSw6HCaSeZSZ8ycpM5l
JDPIZwmTJTJJSSecyTNCcknOkmckzQk8n5M5ycpk0zlJkyUmQ0kzkyZJmZJMpkzMnkh+UKc8J+SZ
yE5OSSh5M5mUhNJKYZnzz5JZJzkkPmSeSZmUJ5mZJYSSzDcklzKThKSFJZDyTMOZJM5MOZMw6ZJp
ks5wz4fJMmeZCyfJkh5k8yFyTkknMmTkwzkMyYc5w5pDzJznmZ8wzmZyTpJJhQyZJZJJ5k2Tk+FJ
OZMzDZDwymZJMkySeE8mT0kmeSeZmFkmZnhLwmUhJ8JMw5LDocJpJ5lJnzJykzmUkM8hnCZMlMkl
JJ5zJM0JySc6SZyTNCTyfkznJymTTOUmTJSZDSTOTJkmZkkymTMyeSH5Qpzwn5JnITk5JKHkzmZS
E0kphmfPPklknOSQ+ZJ5JmZQnmZklhJLMNySXMpOEpIUlkPJMw5kkzkw5kzDpkmmSznDPh8kyZ5k
LJ8mSHmTzIXJOSScyZOTDOQzJhznDmkPMnOeZnzDOZnJOkkmFDJklkknmTZOT4Uk5kzMNkPDKZkk
yTJJ4TyZPSSZ5J5mYWSZmeEvCZSEnwkzDksOhwmknmUmfMnKTOZSQzyGcJkyUySUknnMkzQnJJzp
JnJM0JPJ+TOcnKZNM5SZMlJkNJM5MmSZmSTKZMzJ5IflCnPCfkmchOTkkoeTOZlITSSmGZ88+SWS
c5JD5knkmZlCeZmSWEksw3JJcyk4SkhSWQ8kzDmSTOTDmTMOmSaZLOcM+HyTJnmQsnyZIeZPMhck
5JJzJk5MM5DMmHOcOaQ8yc55mfMM5mck6SSYUMmSWSSeZNk5PhSTmTMw2Q8MpmSTJMknhPJk9JJn
knmZhZJmZ4S8JlISfCTMOSw6HCaSeZSZ8ycpM5lJDPIZwmTAAAAAj7f/+FqIDh1OAtADwASnBYcG
WwckB98Ii+amJCMv2Qeyl4l/QCDUQt0ABSSecyT0JySc6SZyTJQknJzkznJymTTOUmTJTk0kpyZM
kzMkmUySZk8kPyhTmwn5JnITk5JKHJMyZJSElJKYZnz/klknOTD5knJJmSUJOZmSWEksw3JJcyk4
SkhSWQ8kzDmSTOTDmTMOmSbks5wz4fJMmeSQsnyZIeZPOF5OTJzJk5MM5DMmHOcMnIeGTnPMz5hn
zOSdJJMKGTISySTzJsnJ8KTzOeG4eGUzJJkkkk8J5MnKSTPJ8zwuTMzwl4TKQk+EmYclh0OE0k8y
kz5k5SZzKSGeQk4TJkpkkpJPOZJ6E5JOdJM5JkoSTk5yZzk5TJpnKTJkpyaSU5MmSZmSTKZJMyeS
H5QpzYT8kzkJycklDkmZMkpCSklMMz5/ySyTnJh8yTkkzJKEnMzJLCSWYbkkuZScJSQpLIeSZhzJ
JnJhzJmHTJNyWc4Z8PkmTPJIWT5MkPMnnC8nJk5kycmGchmTDnOGTkPDJznmZ8wz5nJOkkmFDJkJ
ZJJ5k2Tk+FJ5nPDcPDKZkkySSSeE8mTlJJnk+Z4XJmZ4S8JlISfCTMOSw6HCaSeZSZ8ycpM5lJDP
IScJkyUySUknnMk9CcknOkmckyUJJyc5M5ycpk0zlJkyU5NJKcmTJMzJJlMkmZPJD8oU5sJ+SZyE
5OSShyTMmSUhJSSmGZ8/5JZJzkw+ZJySZklCTmZklhJLMNySXMpOEpIUlkPJMw5kkzkw5kzDpkm5
LOcM+HyTJnkkLJ8mSHmTzheTkycyZOTDOQzJhznDJyHhk5zzM+YZ8zknSSTChkyEskk8ybJyfCk8
znhuHhlMySZJJJPCeTJykkzyfM8LkzM8JeEykJPhJmHJYdDhNJPMpM+ZOUmcykhnkJOEyZKZJKST
zmSehOSTnSTOSZKEk5Ocmc5OUyaZykyZKcmklOTJkmZkkymSTMnkh+UKc2E/JM5CcnJJQ5JmTJKQ
kpJTDM+f8ksk5yYfMk5JMyShJzMySwklmG5JLmUnCUkKSyHkmYcySZyYcyZh0yTclnOGfD5JkzyS
Fk+TJDzJ5wvJyZOZMnJhnIZkw5zhk5Dwyc55mfMM+ZyTpJJhQyZCWSSeZNk5PhSeZzw3DwymZJMk
kknhPJk5SSZ5PmeFyZmeEvCZSEnwkzDksOhwmknmUmfMnKTOZSQzyEnCZMlMklJJ5zJPQnJJzpJn
JMlCScnOTOcnKZNM5SZMlOTSSnJkyTMySZTJJmTyQ/KFObCfkmchOTkkockzJklISUkphmfP+SWS
c5MPmSckmZJQk5mZJYSSzDcklzKThKSFJZDyTMOZJM5MOZMw6ZJuSznDPh8kyZ5JCyfJkh5k84Xk
5MnMmTkwzkMyYc5wych4ZOc8zPmGfM5J0kkwoZMhLJJPMmycnwpPM54bh4ZTMkmSSSTwnkycpJM8
nzPC5MzPCXhMpCT4SZhyWHQ4TSTzKTPmTlJnMpIZ5CThMmSmSSkk85knoTkk50kzkmShJOTnJnOT
lMmmcpMmSnJpJTkyZJmZJMpkkzJ5IflCnNhPyTOQnJySUOSZkySkJKSUwzPn/JLJOcmHzJOSTMko
SczMksJJZhuSS5lJwlJCksh5JmHMkmcmHMmYdMk3JZzhnw+SZM8khZPkyQ8yecLycmTmTJyYZyGZ
MOc4ZOQ8MnOeZnzDPmck6SSYUMmQlkknmTZOT4UnAAAAAHc4//haiA8aTgamBdYE+gQVAygCNQE+
AETmpK4mXd6Drn97vyuAwMNGgAYbh4ZTMmc5k8J5MnKSTPJPMzCySTM8JeE7CT5JmHJYdCYTSTky
kk8mTlJnOkmfPQnMlMklJJ5zJMlCcknOknySmhPk/JnOSZmTTOUmTJSZDSTOTJyZ5JMpkzMnkhzJ
hkzwnySZyE85kp5M5mUhJSSmGZzJkzklknOTD5knkmZlCfmZJYSSyQlySeZScJSQssh5OYfJOcmH
MmSHmSTJIWTOGfD5JkzzhZPkyQ8knhkLJJySTmTJ5mchmTDnOHNIeZOcnMk+YZzM5J0mcpzJLJJ8
ybJMmcMk5kzMNw8MpmTOcyeE8mTlJJnknmZhZJJmeEvCdhJ8kzDksOhMJpJyZSSeTJykznSTPnoT
mSmSSkk85kmShOSTnST5JTQnyfkznJMzJpnKTJkpMhpJnJk5M8kmUyZmTyQ5kwyZ4T5JM5CecyU8
mczKQkpJTDM5kyZySyTnJh8yTyTMyhPzMksJJZIS5JPMpOEpIWWQ8nMPknOTDmTJDzJJkkLJnDPh
8kyZ5wsnyZIeSTwyFkk5JJzJk8zOQzJhznDmkPMnOTmSfMM5mck6TOU5klkk+ZNkmTOGScyZmG4e
GUzJnOZPCeTJykkzyTzMwskkzPCXhOwk+SZhyWHQmE0k5MpJPJk5SZzpJnz0JzJTJJSSecyTJQnJ
JzpJ8kpoT5PyZzkmZk0zlJkyUmQ0kzkycmeSTKZMzJ5IcyYZM8J8kmchPOZKeTOZlISUkphmcyZM
5JZJzkw+ZJ5JmZQn5mSWEkskJcknmUnCUkLLIeTmHyTnJhzJkh5kkySFkzhnw+SZM84WT5MkPJJ4
ZCySckk5kyeZnIZkw5zhzSHmTnJzJPmGczOSdJnKcySySfMmyTJnDJOZMzDcPDKZkznMnhPJk5SS
Z5J5mYWSSZnhLwnYSfJMw5LDoTCaScmUknkycpM50kz56E5kpkkpJPOZJkoTkk50k+SU0J8n5M5y
TMyaZykyZKTIaSZyZOTPJJlMmZk8kOZMMmeE+STOQnnMlPJnMykJKSUwzOZMmcksk5yYfMk8kzMo
T8zJLCSWSEuSTzKThKSFlkPJzD5Jzkw5kyQ8ySZJCyZwz4fJMmecLJ8mSHkk8MhZJOSScyZPMzkM
yYc5w5pDzJzk5knzDOZnJOkzlOZJZJPmTZJkzhknMmZhuHhlMyZzmTwnkycpJM8k8zMLJJMzwl4T
sJPkmYclh0JhNJOTKSTyZOUmc6SZ89CcyUySUknnMkyUJySc6SfJKaE+T8mc5JmZNM5SZMlJkNJM
5MnJnkkymTMyeSHMmGTPCfJJnITzmSnkzmZSElJKYZnMmTOSWSc5MPmSeSZmUJ+ZklhJLJCXJJ5l
JwlJCyyHk5h8k5yYcyZIeZJMkhZM4Z8PkmTPOFk+TJDySeGQsknJJOZMnmZyGZMOc4c0h5k5ycyT
5hnMzknSZynMksknzJskyZwyTmTMw3DwymZM5zJ4TyZOUkmeSeZmFkkmZ4S8J2EnyTMOSw6Ewmkn
JlJJ5MnKTOdJM+ehOZKZJKSTzmSZKE5JOdJPklNCfJ+TOckzMmmcpMmSkyGkmcmTkzySZTJmZPJD
mTDJnhPkkzkJ5zJTyZzMpCSklMMzmTJnJLJOcmHzJPJMzKE/MySwklkhLkk8yk4SkhZZDycw+Sc5
MOZMkPMkmSQsmcM+HyQAAAB1R//4WogQR070tvTQ9QD1RfWe9gz2jPce5qT9JR/eC7NPfl8igLTD
V4ATIWT5MkPMnmQuSckk5kycmGchmTDnOHNIeZOc8zPmGczOSdJJMoZMkskk8ybJMnwyTmTPDcPD
KZkkyTJJ4TyZOWSZ5J5nhZJJmeEvCZYSfCTMOSw6HCaSeZSZ8ycpM50kM8hJwmTJTJJSSecyTNCc
knOkmckzQk8n5M5ycpk0zlJkyUmQ0kzkyZJmZJMpkzMnkh+YU54T8kzkJ5ySU8mcySkJKSUwzPnn
ySyTnJhPMk8kzJKE/MySwklmEuSS5lJwlJCksh5JmHMkmcmHMmSHTJNyWc4Z8PkmTPMhZPkyQ8ye
ZC5JySTmTJyYZyGZMOc4c0h5k5zzM+YZzM5J0kkyhkySySTzJskyfDJOZM8Nw8MpmSTJMknhPJk5
ZJnknmeFkkmZ4S8JlhJ8JMw5LDocJpJ5lJnzJykznSQzyEnCZMlMklJJ5zJM0JySc6SZyTNCTyfk
znJymTTOUmTJSZDSTOTJkmZkkymTMyeSH5hTnhPyTOQnnJJTyZzJKQkpJTDM+efJLJOcmE8yTyTM
koT8zJLCSWYS5JLmUnCUkKSyHkmYcySZyYcyZIdMk3JZzhnw+SZM8yFk+TJDzJ5kLknJJOZMnJhn
IZkw5zhzSHmTnPMz5hnMzknSSTKGTJLJJPMmyTJ8Mk5kzw3DwymZJMkySeE8mTlkmeSeZ4WSSZnh
LwmWEnwkzDksOhwmknmUmfMnKTOdJDPIScJkyUySUknnMkzQnJJzpJnJM0JPJ+TOcnKZNM5SZMlJ
kNJM5MmSZmSTKZMzJ5IfmFOeE/JM5CecklPJnMkpCSklMMz558ksk5yYTzJPJMyShPzMksJJZhLk
kuZScJSQpLIeSZhzJJnJhzJkh0yTclnOGfD5JkzzIWT5MkPMnmQuSckk5kycmGchmTDnOHNIeZOc
8zPmGczOSdJJMoZMkskk8ybJMnwyTmTPDcPDKZkkyTJJ4TyZOWSZ5J5nhZJJmeEvCZYSfCTMOSw6
HCaSeZSZ8ycpM50kM8hJwmTJTJJSSecyTNCcknOkmckzQk8n5M5ycpk0zlJkyUmQ0kzkyZJmZJMp
kzMnkh+YU54T8kzkJ5ySU8mcySkJKSUwzPnnySyTnJhPMk8kzJKE/MySwklmEuSS5lJwlJCksh5J
mHMkmcmHMmSHTJNyWc4Z8PkmTPMhZPkyQ8yeZC5JySTmTJyYZyGZMOc4c0h5k5zzM+YZzM5J0kky
hkySySTzJskyfDJOZM8Nw8MpmSTJMknhPJk5ZJnknmeFkkmZ4S8JlhJ8JMw5LDocJpJ5lJnzJykz
nSQzyEnCZMlMklJJ5zJM0JySc6SZyTNCTyfkznJymTTOUmTJSZDSTOTJkmZkkymTMyeSH5hTnhPy
TOQnnJJTyZzJKQkpJTDM+efJLJOcmE8yTyTMkoT8zJLCSWYS5JLmUnCUkKSyHkmYcySZyYcyZIdM
k3JZzhnw+SZM8yFk+TJDzJ5kLknJJOZMnJhnIZkw5zhzSHmTnPMz5hnMzknSSTKGTJLJJPMmyTJ8
Mk5kzw3DwymZJMkySeE8mTlkmeSeZ4WSSZnhLwmWEnwkzDksOhwmknmUmfMnKTOdJDPIScJkyUyS
UknnMkzQnJJzpJnJM0JPJ+TOcnKZNM5SZMlJkNJM5MmSZmSTKZMzJ5IfmFOeE/JM5CecklPJnMkp
CSgAAADg3f/4WogRQE4HvghtCQwJmAoUCnsK0AsO5qa4IcfWZ7ZXk49A4L4C3YAGcyZPklknOcPm
SeZmZQnmZklhJKSQlySXMpOEpIUlkPJzDmSTOTDmTJDzJNMlnOGfD5JkzzhZPkyQ8knIZCySckk5
kyeZnIZkw5zhk5Dwyc5OZnzDOZnJOkzlDmSWSSeYTZJkzhknMmeG4eGUzJnOSTwnkyZKSTPJMzMw
skzM8JeHsJPhJmHJYdDhNJOTKTPmTlJnOkmeQzhMmSmSSkk85kmShOSTnST5NNCfJ+TOckzMmmcp
MmSnJpJTkycmZkkymTMyeSHMmFJnhPyTLITzmSnkzmSUhJSSmGZzJk+SWSc5w+ZJ5mZlCeZmSWEk
pJCXJJcyk4SkhSWQ8nMOZJM5MOZMkPMk0yWc4Z8PkmTPOFk+TJDySchkLJJySTmTJ5mchmTDnOGT
kPDJzk5mfMM5mck6TOUOZJZJJ5hNkmTOGScyZ4bh4ZTMmc5JPCeTJkpJM8kzMzCyTMzwl4ewk+Em
Yclh0OE0k5MpM+ZOUmc6SZ5DOEyZKZJKSTzmSZKE5JOdJPk00J8n5M5yTMyaZykyZKcmklOTJyZm
STKZMzJ5IcyYUmeE/JMshPOZKeTOZJSElJKYZnMmT5JZJznD5knmZmUJ5mZJYSSkkJcklzKThKSF
JZDycw5kkzkw5kyQ8yTTJZzhnw+SZM84WT5MkPJJyGQsknJJOZMnmZyGZMOc4ZOQ8MnOTmZ8wzmZ
yTpM5Q5klkknmE2SZM4ZJzJnhuHhlMyZzkk8J5MmSkkzyTMzMLJMzPCXh7CT4SZhyWHQ4TSTkykz
5k5SZzpJnkM4TJkpkkpJPOZJkoTkk50k+TTQnyfkznJMzJpnKTJkpyaSU5MnJmZJMpkzMnkhzJhS
Z4T8kyyE85kp5M5klISUkphmcyZPklknOcPmSeZmZQnmZklhJKSQlySXMpOEpIUlkPJzDmSTOTDm
TJDzJNMlnOGfD5JkzzhZPkyQ8knIZCySckk5kyeZnIZkw5zhk5Dwyc5OZnzDOZnJOkzlDmSWSSeY
TZJkzhknMmeG4eGUzJnOSTwnkyZKSTPJMzMwskzM8JeHsJPhJmHJYdDhNJOTKTPmTlJnOkmeQzhM
mSmSSkk85kmShOSTnST5NNCfJ+TOckzMmmcpMmSnJpJTkycmZkkymTMyeSHMmFJnhPyTLITzmSnk
zmSUhJSSmGZzJk+SWSc5w+ZJ5mZlCeZmSWEkpJCXJJcyk4SkhSWQ8nMOZJM5MOZMkPMk0yWc4Z8P
kmTPOFk+TJDySchkLJJySTmTJ5mchmTDnOGTkPDJzk5mfMM5mck6TOUOZJZJJ5hNkmTOGScyZ4bh
4ZTMmc5JPCeTJkpJM8kzMzCyTMzwl4ewk+EmYclh0OE0k5MpM+ZOUmc6SZ5DOEyZKZJKSTzmSZKE
5JOdJPk00J8n5M5yTMyaZykyZKcmklOTJyZmSTKZMzJ5IcyYUmeE/JMshPOZKeTOZJSElJKYZnMm
T5JZJznD5knmZmUJ5mZJYSSkkJcklzKThKSFJZDycw5kkzkw5kyQ8yTTJZzhnw+SZM84WT5MkPJJ
yGQsknJJOZMnmZyGZMOc4ZOQ8MnOTmZ8wzmZyTpM5Q5klkknmE2SZM4ZJzJnhuHhlMyZzkk8J5Mm
SkkzyTMzMLJMzPCXh7CT4SZhyWHQ4TSTkykz5k5SZzpJnkM4TJkpkkpJPOZJkoTAAAAAhNj/+FqI
EklOAWsAcv94/n/9ifyX+6z6yuamLyPN1newF5b/SSChwv8AGkmckzQk8nOTOckzMmmcpMmSnmJJ
TkyZJmZJMpkkzJ5IflCnPCfkmchOTkkockzJklISUkphmfP+SWSc5MPmSckmZJQnmZklhJLMNySX
MpOEpIUlkPJMw5kkzkw5kyQ6ZJuSznDPh8kyZ5JCyfJkh5k8yFyTkycyZPMzkMyYc5wyTIHhk5zz
M+YZ8zknSSTChkySySTzJsnJ8KTzOeG4eGUzJJkkkk8J5MnKSTPJ8zwskzM8JeEykJPhJmHJYdDh
NJPMpM+ZOUmc6SGeQk4TJkpkkpJPOZJ6E5JOdJM5JmhJ5Ocmc5JmZNM5SZMlPMSSnJkyTMySZTJJ
mTyQ/KFOeE/JM5CcnJJQ5JmTJKQkpJTDM+f8ksk5yYfMk5JMyShPMzJLCSWYbkkuZScJSQpLIeSZ
hzJJnJhzJkh0yTclnOGfD5JkzySFk+TJDzJ5kLknJk5kyeZnIZkw5zhkmQPDJznmZ8wz5nJOkkmF
DJklkknmTZOT4Unmc8Nw8MpmSTJJJJ4TyZOUkmeT5nhZJmZ4S8JlISfCTMOSw6HCaSeZSZ8ycpM5
0kM8hJwmTJTJJSSecyT0JySc6SZyTNCTyc5M5yTMyaZykyZKeYklOTJkmZkkymSTMnkh+UKc8J+S
ZyE5OSShyTMmSUhJSSmGZ8/5JZJzkw+ZJySZklCeZmSWEksw3JJcyk4SkhSWQ8kzDmSTOTDmTJDp
km5LOcM+HyTJnkkLJ8mSHmTzIXJOTJzJk8zOQzJhznDJMgeGTnPMz5hnzOSdJJMKGTJLJJPMmycn
wpPM54bh4ZTMkmSSSTwnkycpJM8nzPCyTMzwl4TKQk+EmYclh0OE0k8ykz5k5SZzpIZ5CThMmSmS
Skk85knoTkk50kzkmaEnk5yZzkmZk0zlJkyU8xJKcmTJMzJJlMkmZPJD8oU54T8kzkJycklDkmZM
kpCSklMMz5/ySyTnJh8yTkkzJKE8zMksJJZhuSS5lJwlJCksh5JmHMkmcmHMmSHTJNyWc4Z8PkmT
PJIWT5MkPMnmQuScmTmTJ5mchmTDnOGSZA8MnOeZnzDPmck6SSYUMmSWSSeZNk5PhSeZzw3DwymZ
JMkkknhPJk5SSZ5PmeFkmZnhLwmUhJ8JMw5LDocJpJ5lJnzJykznSQzyEnCZMlMklJJ5zJPQnJJz
pJnJM0JPJzkznJMzJpnKTJkp5iSU5MmSZmSTKZJMyeSH5Qpzwn5JnITk5JKHJMyZJSElJKYZnz/k
lknOTD5knJJmSUJ5mZJYSSzDcklzKThKSFJZDyTMOZJM5MOZMkOmSbks5wz4fJMmeSQsnyZIeZPM
hck5MnMmTzM5DMmHOcMkyB4ZOc8zPmGfM5J0kkwoZMkskk8ybJyfCk8znhuHhlMySZJJJPCeTJyk
kzyfM8LJMzPCXhMpCT4SZhyWHQ4TSTzKTPmTlJnOkhnkJOEyZKZJKSTzmSehOSTnSTOSZoSeTnJn
OSZmTTOUmTJTzEkpyZMkzMkmUySZk8kPyhTnhPyTOQnJySUOSZkySkJKSUwzPn/JLJOcmHzJOSTM
koTzMySwklmG5JLmUnCUkKSyHkmYcySZyYcyZIdMk3JZzhnw+SZM8khZPkyQ8yeZC5JyZOZMnmZy
GZMOc4ZJkDwyc55mfMM+ZyTpJJhQyZJZJJ5k2Tk+FJ5nPDcPDKZkkwAAAAD/jv/4WogTTk72c/cC
96L4UvkR+d36tfuX5qRPJrfgr7CPdN8cAMKDaoAcJ5MmSkkzyTMJMw5JJmeEvCdknyTKHJYTQmEl
JJkykkzJk5SZzpJ/PScyUySUkhOcyTJQnJJzpJ8mmk+T8mc5JmZOSHKTJkpMhpJTkpOTPkmUzmZP
JDmTDJnhPkkypCecyU2TOZlISUkphmcyZMySWSc5w+ZJ5lzKT8zJLCSWSE8knmFJwlkLLh85h8zn
JhzJkh5JJMkhyZwz4eyZM84WT5MkPJJyGQ5JOSScyZPMzk6TDnOHNIeGThycySeYZzM5J0mcpzJL
JJ8whskyZwyE5kzMNw8MpmTOcz4TyZMlJJnkmYSZhySTM8JeE7JPkmUOSwmhMJKSTJlJJmTJykzn
ST+ek5kpkkpJCc5kmShOSTnST5NNJ8n5M5yTMyckOUmTJSZDSSnJScmfJMpnMyeSHMmGTPCfJJlS
E85kpsmczKQkpJTDM5kyZkksk5zh8yTzLmUn5mSWEkskJ5JPMKThLIWXD5zD5nOTDmTJDySSZJDk
zhnw9kyZ5wsnyZIeSTkMhySckk5kyeZnJ0mHOcOaQ8MnDk5kk8wzmZyTpM5TmSWST5hDZJkzhkJz
JmYbh4ZTMmc5nwnkyZKSTPJMwkzDkkmZ4S8J2SfJMoclhNCYSUkmTKSTMmTlJnOkn89JzJTJJSSE
5zJMlCcknOknyaaT5PyZzkmZk5IcpMmSkyGklOSk5M+SZTOZk8kOZMMmeE+STKkJ5zJTZM5mUhJS
SmGZzJkzJJZJznD5knmXMpPzMksJJZITySeYUnCWQsuHzmHzOcmHMmSHkkkySHJnDPh7JkzzhZPk
yQ8knIZDkk5JJzJk8zOTpMOc4c0h4ZOHJzJJ5hnMzknSZynMksknzCGyTJnDITmTMw3DwymZM5zP
hPJkyUkmeSZhJmHJJMzwl4Tsk+SZQ5LCaEwkpJMmUkmZMnKTOdJP56TmSmSSkkJzmSZKE5JOdJPk
00nyfkznJMzJyQ5SZMlJkNJKclJyZ8kymczJ5IcyYZM8J8kmVITzmSmyZzMpCSklMMzmTJmSSyTn
OHzJPMuZSfmZJYSSyQnkk8wpOEshZcPnMPmc5MOZMkPJJJkkOTOGfD2TJnnCyfJkh5JOQyHJJyST
mTJ5mcnSYc5w5pDwycOTmSTzDOZnJOkzlOZJZJPmENkmTOGQnMmZhuHhlMyZzmfCeTJkpJM8kzCT
MOSSZnhLwnZJ8kyhyWE0JhJSSZMpJMyZOUmc6Sfz0nMlMklJITnMkyUJySc6SfJppPk/JnOSZmTk
hykyZKTIaSU5KTkz5JlM5mTyQ5kwyZ4T5JMqQnnMlNkzmZSElJKYZnMmTMklknOcPmSeZcyk/MyS
wklkhPJJ5hScJZCy4fOYfM5yYcyZIeSSTJIcmcM+HsmTPOFk+TJDySchkOSTkknMmTzM5Okw5zhz
SHhk4cnMknmGczOSdJnKcySySfMIbJMmcMhOZMzDcPDKZkznM+E8mTJSSZ5JmEmYckkzPCXhOyT5
JlDksJoTCSkkyZSSZkycpM50k/npOZKZJKSQnOZJkoTkk50k+TTSfJ+TOckzMnJDlJkyUmQ0kpyU
nJnyTKZzMnkhzJhkzwnySZUhPOZKbJnMykJKSUwzOZMmZJLJOc4fMk8y5lJ+ZklhJLJCeSTzCk4S
yFlw+cw+Zzkw5kyQ8kkmSQ5M4Z8PZMmecLJ8mSHkgAAAAO6m//haiBRbTgrCCwULMwtLC04LPAsT
CtbmpdgjZ9p7tDeLDzGgrQMogAFkk5JJzJk5MM5DMmHOcOaQ8yc55mfMMyZnJOkyZQyZJZJJ5k2S
ZPhknMmZhsh4ZTMknOSTwnkycpJM8k8zMLJJMzwl4TLCT4SZhyWHQ4TSTkykk8mTlJnOkmeQzhMm
SmSSkk85kmShOSTnSTOSZoT5PyZzk5TJpnKTJkpMhpJnJkyTMySZTOZk8kOcwpzwn5JnITzkkp5M
5mUhNJKYZnyZPklknOTD5knkmZlCfmZJYSSzCXJJcyk4SkhSWQ8nMPknOTDmTJDzJNMlnOGfD5Jk
zzhZPkyQ8yeZCySckk5kycmGchmTDnOHNIeZOc8zPmGZMzknSZMoZMkskk8ybJMnwyTmTMw2Q8Mp
mSTnJJ4TyZOUkmeSeZmFkkmZ4S8JlhJ8JMw5LDocJpJyZSSeTJykznSTPIZwmTJTJJSSecyTJQnJ
JzpJnJM0J8n5M5ycpk0zlJkyUmQ0kzkyZJmZJMpnMyeSHOYU54T8kzkJ5ySU8mczKQmklMMz5Mny
SyTnJh8yTyTMyhPzMksJJZhLkkuZScJSQpLIeTmHyTnJhzJkh5kmmSznDPh8kyZ5wsnyZIeZPMhZ
JOSScyZOTDOQzJhznDmkPMnOeZnzDMmZyTpMmUMmSWSSeZNkmT4ZJzJmYbIeGUzJJzkk8J5MnKST
PJPMzCySTM8JeEywk+EmYclh0OE0k5MpJPJk5SZzpJnkM4TJkpkkpJPOZJkoTkk50kzkmaE+T8mc
5OUyaZykyZKTIaSZyZMkzMkmUzmZPJDnMKc8J+SZyE85JKeTOZlITSSmGZ8mT5JZJzkw+ZJ5JmZQ
n5mSWEkswlySXMpOEpIUlkPJzD5Jzkw5kyQ8yTTJZzhnw+SZM84WT5MkPMnmQsknJJOZMnJhnIZk
w5zhzSHmTnPMz5hmTM5J0mTKGTJLJJPMmyTJ8Mk5kzMNkPDKZkk5ySeE8mTlJJnknmZhZJJmeEvC
ZYSfCTMOSw6HCaScmUknkycpM50kzyGcJkyUySUknnMkyUJySc6SZyTNCfJ+TOcnKZNM5SZMlJkN
JM5MmSZmSTKZzMnkhzmFOeE/JM5CecklPJnMykJpJTDM+TJ8ksk5yYfMk8kzMoT8zJLCSWYS5JLm
UnCUkKSyHk5h8k5yYcyZIeZJpks5wz4fJMmecLJ8mSHmTzIWSTkknMmTkwzkMyYc5w5pDzJznmZ8
wzJmck6TJlDJklkknmTZJk+GScyZmGyHhlMySc5JPCeTJykkzyTzMwskkzPCXhMsJPhJmHJYdDhN
JOTKSTyZOUmc6SZ5DOEyZKZJKSTzmSZKE5JOdJM5JmhPk/JnOTlMmmcpMmSkyGkmcmTJMzJJlM5m
TyQ5zCnPCfkmchPOSSnkzmZSE0kphmfJk+SWSc5MPmSeSZmUJ+ZklhJLMJcklzKThKSFJZDycw+S
c5MOZMkPMk0yWc4Z8PkmTPOFk+TJDzJ5kLJJySTmTJyYZyGZMOc4c0h5k5zzM+YZkzOSdJkyhkyS
ySTzJskyfDJOZMzDZDwymZJOcknhPJk5SSZ5J5mYWSSZnhLwmWEnwkzDksOhwmknJlJJ5MnKTOdJ
M8hnCZMlMklJJ5zJMlCcknOkmckzQnyfkznJymTTOUmTJSZDSTOTJkmZkkymczJ5Ic5hTnhPyTOQ
nnJJTyZzMpCaSUwzPkyfJLJIAAAAxD//+FqIFVxO+9b68voY+Uj4hffR9yz2mOam4iG31Pe195bv
SUC2gtMAAfMk8kzMoTzMySwklmEuSS5lJwlJCksh5OYcySZyYcyZIeZJpks5wz4fJMmecLJ8mSHm
TkyFkk5JJzJk8zOQzJhznDnIeGTnPMz5hnMzknSZyhkySySTzJskyZwpJzJmYbh4ZTMmZOSTwnky
ZKSTPJPMzCyTMzwl4TLCT4SZhyWHQ4TSTkykz5k5SZzpJnkM4TJkpkkpJPOZJkoTkk50kzk5oT5P
yZzkmZk0zlJkyUmTSSnJkyTMySZTJmZPJDmTCnPCfkmchPOZKHkzmZSElJKYZnM5PklknOcPmSeS
ZmUJ5mZJYSSzCXJJcyk4SkhSWQ8nMOZJM5MOZMkPMk0yWc4Z8PkmTPOFk+TJDzJyZCySckk5kyeZ
nIZkw5zhzkPDJznmZ8wzmZyTpM5QyZJZJJ5k2SZM4Uk5kzMNw8MpmTMnJJ4TyZMlJJnknmZhZJmZ
4S8JlhJ8JMw5LDocJpJyZSZ8ycpM50kzyGcJkyUySUknnMkyUJySc6SZyc0J8n5M5yTMyaZykyZK
TJpJTkyZJmZJMpkzMnkhzJhTnhPyTOQnnMlDyZzMpCSklMMzmcnySyTnOHzJPJMzKE8zMksJJZhL
kkuZScJSQpLIeTmHMkmcmHMmSHmSaZLOcM+HyTJnnCyfJkh5k5MhZJOSScyZPMzkMyYc5w5yHhk5
zzM+YZzM5J0mcoZMkskk8ybJMmcKScyZmG4eGUzJmTkk8J5MmSkkzyTzMwskzM8JeEywk+EmYclh
0OE0k5MpM+ZOUmc6SZ5DOEyZKZJKSTzmSZKE5JOdJM5OaE+T8mc5JmZNM5SZMlJk0kpyZMkzMkmU
yZmTyQ5kwpzwn5JnITzmSh5M5mUhJSSmGZzOT5JZJznD5knkmZlCeZmSWEkswlySXMpOEpIUlkPJ
zDmSTOTDmTJDzJNMlnOGfD5JkzzhZPkyQ8ycmQsknJJOZMnmZyGZMOc4c5Dwyc55mfMM5mck6TOU
MmSWSSeZNkmTOFJOZMzDcPDKZkzJySeE8mTJSSZ5J5mYWSZmeEvCZYSfCTMOSw6HCaScmUmfMnKT
OdJM8hnCZMlMklJJ5zJMlCcknOkmcnNCfJ+TOckzMmmcpMmSkyaSU5MmSZmSTKZMzJ5IcyYU54T8
kzkJ5zJQ8mczKQkpJTDM5nJ8ksk5zh8yTyTMyhPMzJLCSWYS5JLmUnCUkKSyHk5hzJJnJhzJkh5k
mmSznDPh8kyZ5wsnyZIeZOTIWSTkknMmTzM5DMmHOcOch4ZOc8zPmGczOSdJnKGTJLJJPMmyTJnC
knMmZhuHhlMyZk5JPCeTJkpJM8k8zMLJMzPCXhMsJPhJmHJYdDhNJOTKTPmTlJnOkmeQzhMmSmSS
kk85kmShOSTnSTOTmhPk/JnOSZmTTOUmTJSZNJKcmTJMzJJlMmZk8kOZMKc8J+SZyE85koeTOZlI
SUkphmczk+SWSc5w+ZJ5JmZQnmZklhJLMJcklzKThKSFJZDycw5kkzkw5kyQ8yTTJZzhnw+SZM84
WT5MkPMnJkLJJySTmTJ5mchmTDnOHOQ8MnOeZnzDOZnJOkzlDJklkknmTZJkzhSTmTMw3DwymZMy
cknhPJkyUkmeSeZmFkmZnhLwmWEnwkzDksOhwmknJlJnzJykznSTPIZwmTJTJJSSecyTJQnJJzpJ
nJzQnyAAAABb0E9nZ1MABIAyAgAAAAAAy1dlFAQAAACOdJRDOP//////H///////Hv//////FP//
////Gv//////Gf//////If//////FP//////Hf//////HP+C//haiBZVTvqN+238Vv1G/jv/MwAt
ASfmpSolDdyjst+BXyXAwYM7ABOckymTTOUmTJTk0kzkyZJmZJMpkkzJ5IflKc2E/JMqQnnJJQ5J
mTJKQkpJTDM+f8ksk5yYfMk8kzJKEnMzJLCSWYS5JLmUnCUkKSyHkmYcySZyYcyZIdyTclnOGfD5
JkzySFk+TJDzJ5kLycmTmTJ5hnIZkw5zhk5DzJznmZ8wz5nJOkkmGGTISySTzCGyTJ8KTzOeG4eG
UzJJkkkk8J5MnKSTPJPM8LkzM8JeEywk+EmYclh0OE0k8ykz5k5SZzpISeQk4TJkpkkpJPOZJ6E5
JOdJM5JmhJOTnJnOSZTJpnKTJkpyaSZyZMkzMkmUySZk8kPylObCfkmVITzkkockzJklISUkphmf
P+SWSc5MPmSeSZklCTmZklhJLMJcklzKThKSFJZDyTMOZJM5MOZMkO5JuSznDPh8kyZ5JCyfJkh5
k8yF5OTJzJk8wzkMyYc5wych5k5zzM+YZ8zknSSTDDJkJZJJ5hDZJk+FJ5nPDcPDKZkkySSSeE8m
TlJJnknmeFyZmeEvCZYSfCTMOSw6HCaSeZSZ8ycpM50kJPIScJkyUySUknnMk9CcknOkmckzQknJ
zkznJMpk0zlJkyU5NJM5MmSZmSTKZJMyeSH5SnNhPyTKkJ5ySUOSZkySkJKSUwzPn/JLJOcmHzJP
JMyShJzMySwklmEuSS5lJwlJCksh5JmHMkmcmHMmSHck3JZzhnw+SZM8khZPkyQ8yeZC8nJk5kye
YZyGZMOc4ZOQ8yc55mfMM+ZyTpJJhhkyEskk8whskyfCk8znhuHhlMySZJJJPCeTJykkzyTzPC5M
zPCXhMsJPhJmHJYdDhNJPMpM+ZOUmc6SEnkJOEyZKZJKSTzmSehOSTnSTOSZoSTk5yZzkmUyaZyk
yZKcmkmcmTJMzJJlMkmZPJD8pTmwn5JlSE85JKHJMyZJSElJKYZnz/klknOTD5knkmZJQk5mZJYS
SzCXJJcyk4SkhSWQ8kzDmSTOTDmTJDuSbks5wz4fJMmeSQsnyZIeZPMheTkycyZPMM5DMmHOcMnI
eZOc8zPmGfM5J0kkwwyZCWSSeYQ2SZPhSeZzw3DwymZJMkkknhPJk5SSZ5J5nhcmZnhLwmWEnwkz
DksOhwmknmUmfMnKTOdJCTyEnCZMlMklJJ5zJPQnJJzpJnJM0JJyc5M5yTKZNM5SZMlOTSTOTJkm
ZkkymSTMnkh+UpzYT8kypCecklDkmZMkpCSklMMz5/ySyTnJh8yTyTMkoSczMksJJZhLkkuZScJS
QpLIeSZhzJJnJhzJkh3JNyWc4Z8PkmTPJIWT5MkPMnmQvJyZOZMnmGchmTDnOGTkPMnOeZnzDPmc
k6SSYYZMhLJJPMIbJMnwpPM54bh4ZTMkmSSSTwnkycpJM8k8zwuTMzwl4TLCT4SZhyWHQ4TSTzKT
PmTlJnOkhJ5CThMmSmSSkk85knoTkk50kzkmaEk5Ocmc5JlMmmcpMmSnJpJnJkyTMySZTJJmTyQ/
KU5sJ+SZUhPOSShyTMmSUhJSSmGZ8/5JZJzkw+ZJ5JmSUJOZmSWEkswlySXMpOEpIUlkPJMw5kkz
kw5kyQ7km5LOcM+HyTJnkkLJ8mSHmTzIXk5MnMmTzDOQzJhznDJyHmTnPMz5hnzOSdJJMMMmQlkk
nmENkmT4Unmc8Nw8MpmSTJJJJ4TyZOUkmYAAAAA22f/4WogXUk4LHQrjCpUKMwm9CTQImgfv5qRK
JpXhP7FHck8ZgMlDaQABJmFkkmZ4S8J2SfJMoclhNCYSUkmTKSTMmTlJnOkn89JzJTJJSSE5zJMl
CcknOknyaaT5PyZzkmZk5IcpMmSkyGklOSk5M+SZTJmZPJDmTDJnhPkkypCecyU2TOZlISUkphmc
yZMySWSc5w+ZJ5lzKE/MySwklkhPJJ5hScJZCy4fOYfM5yYcyZIeSSTJIcmcM+HsmTPOFk+TJDyS
chkOSTkknMmTzM5Okw5zhzSHhk4cnMknmGczOSdJnKcySySfMIbJMmcMhOZMzDcPDKZkznM+E8mT
JSSZ5JmEmYWSSZnhLwnZJ8kyhyWE0JhJSSZMpJMyZOUmc6Sfz0nMlMklJITnMkyUJySc6SfJppPk
/JnOSZmTkhykyZKTIaSU5KTkz5JlMmZk8kOZMMmeE+STKkJ5zJTZM5mUhJSSmGZzJkzJJZJznD5k
nmXMoT8zJLCSWSE8knmFJwlkLLh85h8znJhzJkh5JJMkhyZwz4eyZM84WT5MkPJJyGQ5JOSScyZP
Mzk6TDnOHNIeGThycySeYZzM5J0mcpzJLJJ8whskyZwyE5kzMNw8MpmTOcz4TyZMlJJnkmYSZhZJ
JmeEvCdknyTKHJYTQmElJJkykkzJk5SZzpJ/PScyUySUkhOcyTJQnJJzpJ8mmk+T8mc5JmZOSHKT
JkpMhpJTkpOTPkmUyZmTyQ5kwyZ4T5JMqQnnMlNkzmZSElJKYZnMmTMklknOcPmSeZcyhPzMksJJ
ZITySeYUnCWQsuHzmHzOcmHMmSHkkkySHJnDPh7JkzzhZPkyQ8knIZDkk5JJzJk8zOTpMOc4c0h4
ZOHJzJJ5hnMzknSZynMksknzCGyTJnDITmTMw3DwymZM5zPhPJkyUkmeSZhJmFkkmZ4S8J2SfJMo
clhNCYSUkmTKSTMmTlJnOkn89JzJTJJSSE5zJMlCcknOknyaaT5PyZzkmZk5IcpMmSkyGklOSk5M
+SZTJmZPJDmTDJnhPkkypCecyU2TOZlISUkphmcyZMySWSc5w+ZJ5lzKE/MySwklkhPJJ5hScJZC
y4fOYfM5yYcyZIeSSTJIcmcM+HsmTPOFk+TJDySchkOSTkknMmTzM5Okw5zhzSHhk4cnMknmGczO
SdJnKcySySfMIbJMmcMhOZMzDcPDKZkznM+E8mTJSSZ5JmEmYWSSZnhLwnZJ8kyhyWE0JhJSSZMp
JMyZOUmc6Sfz0nMlMklJITnMkyUJySc6SfJppPk/JnOSZmTkhykyZKTIaSU5KTkz5JlMmZk8kOZM
MmeE+STKkJ5zJTZM5mUhJSSmGZzJkzJJZJznD5knmXMoT8zJLCSWSE8knmFJwlkLLh85h8znJhzJ
kh5JJMkhyZwz4eyZM84WT5MkPJJyGQ5JOSScyZPMzk6TDnOHNIeGThycySeYZzM5J0mcpzJLJJ8w
hskyZwyE5kzMNw8MpmTOcz4TyZMlJJnkmYSZhZJJmeEvCdknyTKHJYTQmElJJkykkzJk5SZzpJ/P
ScyUySUkhOcyTJQnJJzpJ8mmk+T8mc5JmZOSHKTJkpMhpJTkpOTPkmUyZmTyQ5kwyZ4T5JMqQnnM
lNkzmZSElJKYZnMmTMklknOcPmSeZcyhPzMksJJZITySeYUnCWQsuHzmHzOcmHMmSHkkkySHJnDP
h7JkzzhZPkyQ8knIZDkk5JJzJkwAAAAvZP/4WogYf073Sfay9i31uvVc9RH03PS75qXgI1/a57QH
g2814NRC+YASGZMOc4c0h5k5zzM+YZzM5J0mcocySySTzJskyZwyTmTMw3DwymZM5ySeE8mTlJJn
knmZhZJJmeEvCZYSfCTMOSw6HCaScmUknkycpM50kzyGcJkyUySUknnMkyUJySc6SZyTNCfJ+TOc
kzMmmcpMmSkyGkmcmTJMzJJlMmZk8kOZMKTPCfkmchPOZKeTOZlISUkphmcyZPklknOTD5knkmZl
CfmZJYSSzCXJJcyk4SkhSWQ8nMPknOTDmTJDzJNMlnOGfD5JkzzhZPkyQ8yeZCySckk5kyeZnIZk
w5zhzSHmTnPMz5hnMzknSZyhzJLJJPMmyTJnDJOZMzDcPDKZkznJJ4TyZOUkmeSeZmFkkmZ4S8Jl
hJ8JMw5LDocJpJyZSSeTJykznSTPIZwmTJTJJSSecyTJQnJJzpJnJM0J8n5M5yTMyaZykyZKTIaS
ZyZMkzMkmUyZmTyQ5kwpM8J+SZyE85kp5M5mUhJSSmGZzJk+SWSc5MPmSeSZmUJ+ZklhJLMJcklz
KThKSFJZDycw+Sc5MOZMkPMk0yWc4Z8PkmTPOFk+TJDzJ5kLJJySTmTJ5mchmTDnOHNIeZOc8zPm
GczOSdJnKHMkskk8ybJMmcMk5kzMNw8MpmTOcknhPJk5SSZ5J5mYWSSZnhLwmWEnwkzDksOhwmkn
JlJJ5MnKTOdJM8hnCZMlMklJJ5zJMlCcknOkmckzQnyfkznJMzJpnKTJkpMhpJnJkyTMySZTJmZP
JDmTCkzwn5JnITzmSnkzmZSElJKYZnMmT5JZJzkw+ZJ5JmZQn5mSWEkswlySXMpOEpIUlkPJzD5J
zkw5kyQ8yTTJZzhnw+SZM84WT5MkPMnmQsknJJOZMnmZyGZMOc4c0h5k5zzM+YZzM5J0mcocySyS
TzJskyZwyTmTMw3DwymZM5ySeE8mTlJJnknmZhZJJmeEvCZYSfCTMOSw6HCaScmUknkycpM50kzy
GcJkyUySUknnMkyUJySc6SZyTNCfJ+TOckzMmmcpMmSkyGkmcmTJMzJJlMmZk8kOZMKTPCfkmchP
OZKeTOZlISUkphmcyZPklknOTD5knkmZlCfmZJYSSzCXJJcyk4SkhSWQ8nMPknOTDmTJDzJNMlnO
GfD5JkzzhZPkyQ8yeZCySckk5kyeZnIZkw5zhzSHmTnPMz5hnMzknSZyhzJLJJPMmyTJnDJOZMzD
cPDKZkznJJ4TyZOUkmeSeZmFkkmZ4S8JlhJ8JMw5LDocJpJyZSSeTJykznSTPIZwmTJTJJSSecyT
JQnJJzpJnJM0J8n5M5yTMyaZykyZKTIaSZyZMkzMkmUyZmTyQ5kwpM8J+SZyE85kp5M5mUhJSSmG
ZzJk+SWSc5MPmSeSZmUJ+ZklhJLMJcklzKThKSFJZDycw+Sc5MOZMkPMk0yWc4Z8PkmTPOFk+TJD
zJ5kLJJySTmTJ5mchmTDnOHNIeZOc8zPmGczOSdJnKHMkskk8ybJMmcMk5kzMNw8MpmTOcknhPJk
5SSZ5J5mYWSSZnhLwmWEnwkzDksOhwmknJlJJ5MnKTOdJM8hnCZMlMklJJ5zJMlCcknOkmckzQny
fkznJMzJpnKTJkpMhpJnJkyTMySZTJmZPJDmTCkzwn5JnITzmSnkzmZSElJKYZnMmT5JZJzkw+ZJ
5JmZQgAAADoz//haiBl4TgAAAPoB8gLmA9UEvAWbBm7mpgkjhdkTsheJb0HAyYLrAAZJYSSzDckl
zKThKSFJZDyTMOZJM5MOZMkOmSaZLOcM+HyTJnmQsnyZIeZPMhZJOSScyZOTM5DMmHOcOch4ZOc8
zPmGczOSdJJMKGTJLJJPMmycnwpPM54bh4ZTMkmSZJPCeTJykkzyTzMwskzM8JeEykJPhJmHJYdD
hNJPMpM+ZOUmc6SGeQzhMmSmSSkk85kmaE5JOdJM5JmhPk/JnOTmZNM5SZMlJk0kpyZMkzMkmUyZ
mTyQ/KFOeE/JM5CcnJJQ5JmTJKQkpJTDM+efJLJOcmHzJPJMzKE8zMksJJZhuSS5lJwlJCksh5Jm
HMkmcmHMmSHTJNMlnOGfD5JkzzIWT5MkPMnmQsknJJOZMnJmchmTDnOHOQ8MnOeZnzDOZnJOkkmF
DJklkknmTZOT4Unmc8Nw8MpmSTJMknhPJk5SSZ5J5mYWSZmeEvCZSEnwkzDksOhwmknmUmfMnKTO
dJDPIZwmTJTJJSSecyTNCcknOkmckzQnyfkznJzMmmcpMmSkyaSU5MmSZmSTKZMzJ5IflCnPCfkm
chOTkkockzJklISUkphmfPPklknOTD5knkmZlCeZmSWEksw3JJcyk4SkhSWQ8kzDmSTOTDmTJDpk
mmSznDPh8kyZ5kLJ8mSHmTzIWSTkknMmTkzOQzJhznDnIeGTnPMz5hnMzknSSTChkySySTzJsnJ8
KTzOeG4eGUzJJkmSTwnkycpJM8k8zMLJMzPCXhMpCT4SZhyWHQ4TSTzKTPmTlJnOkhnkM4TJkpkk
pJPOZJmhOSTnSTOSZoT5PyZzk5mTTOUmTJSZNJKcmTJMzJJlMmZk8kPyhTnhPyTOQnJySUOSZkyS
kJKSUwzPnnySyTnJh8yTyTMyhPMzJLCSWYbkkuZScJSQpLIeSZhzJJnJhzJkh0yTTJZzhnw+SZM8
yFk+TJDzJ5kLJJySTmTJyZnIZkw5zhzkPDJznmZ8wzmZyTpJJhQyZJZJJ5k2Tk+FJ5nPDcPDKZkk
yTJJ4TyZOUkmeSeZmFkmZnhLwmUhJ8JMw5LDocJpJ5lJnzJykznSQzyGcJkyUySUknnMkzQnJJzp
JnJM0J8n5M5yczJpnKTJkpMmklOTJkmZkkymTMyeSH5Qpzwn5JnITk5JKHJMyZJSElJKYZnzz5JZ
Jzkw+ZJ5JmZQnmZklhJLMNySXMpOEpIUlkPJMw5kkzkw5kyQ6ZJpks5wz4fJMmeZCyfJkh5k8yFk
k5JJzJk5MzkMyYc5w5yHhk5zzM+YZzM5J0kkwoZMkskk8ybJyfCk8znhuHhlMySZJkk8J5MnKSTP
JPMzCyTMzwl4TKQk+EmYclh0OE0k8ykz5k5SZzpIZ5DOEyZKZJKSTzmSZoTkk50kzkmaE+T8mc5O
Zk0zlJkyUmTSSnJkyTMySZTJmZPJD8oU54T8kzkJycklDkmZMkpCSklMMz558ksk5yYfMk8kzMoT
zMySwklmG5JLmUnCUkKSyHkmYcySZyYcyZIdMk0yWc4Z8PkmTPMhZPkyQ8yeZCySckk5kycmZyGZ
MOc4c5Dwyc55mfMM5mck6SSYUMmSWSSeZNk5PhSeZzw3DwymZJMkySeE8mTlJJnknmZhZJmZ4S8J
lISfCTMOSw6HCaSeZSZ8ycpM50kM8hnCZMlMklJJ5zJM0JySc6SZyTNCfJ+TOcnMyaZwAAAAJR3/
+FqIGnFOCLgIDwdZBpQFwgTmBAADEuaknSYT34Owx3nvIMC8w16ABKTIaSU5MnJnkkymTMyeSHMm
GTPCfkmVITzmSnkzmZSElJKYZnMmTOSWSc5w+ZJ5JmZQn5mSWEkskJcknmUnCUkLLIeTmHyTnJhz
Jkh5kkzIWTOGfD5JkzzhZPkyQ8knhkLJJySTmTJ5mchmTDnOHNIeGTnJzJPmGczOSdJnKcySySTz
CGyTJnDJOZMzDcPDKZkznMnhPJkyUkmeSeZmFkkmZ4S8J2EnyTMOSw6EwmknJlJJ5MnKTOdJM+Zo
TmSmSSkk85kmShOSTnST5JTQnyfkznJMzJpnKTJkpMhpJTkycmeSTKZMzJ5IcyYZM8J+SZUhPOZK
eTOZlISUkphmcyZM5JZJznD5knkmZlCfmZJYSSyQlySeZScJSQssh5OYfJOcmHMmSHmSTMhZM4Z8
PkmTPOFk+TJDySeGQsknJJOZMnmZyGZMOc4c0h4ZOcnMk+YZzM5J0mcpzJLJJPMIbJMmcMk5kzMN
w8MpmTOcyeE8mTJSSZ5J5mYWSSZnhLwnYSfJMw5LDoTCaScmUknkycpM50kz5mhOZKZJKSTzmSZK
E5JOdJPklNCfJ+TOckzMmmcpMmSkyGklOTJyZ5JMpkzMnkhzJhkzwn5JlSE85kp5M5mUhJSSmGZz
JkzklknOcPmSeSZmUJ+ZklhJLJCXJJ5lJwlJCyyHk5h8k5yYcyZIeZJMyFkzhnw+SZM84WT5MkPJ
J4ZCySckk5kyeZnIZkw5zhzSHhk5ycyT5hnMzknSZynMkskk8whskyZwyTmTMw3DwymZM5zJ4TyZ
MlJJnknmZhZJJmeEvCdhJ8kzDksOhMJpJyZSSeTJykznSTPmaE5kpkkpJPOZJkoTkk50k+SU0J8n
5M5yTMyaZykyZKTIaSU5MnJnkkymTMyeSHMmGTPCfkmVITzmSnkzmZSElJKYZnMmTOSWSc5w+ZJ5
JmZQn5mSWEkskJcknmUnCUkLLIeTmHyTnJhzJkh5kkzIWTOGfD5JkzzhZPkyQ8knhkLJJySTmTJ5
mchmTDnOHNIeGTnJzJPmGczOSdJnKcySySTzCGyTJnDJOZMzDcPDKZkznMnhPJkyUkmeSeZmFkkm
Z4S8J2EnyTMOSw6EwmknJlJJ5MnKTOdJM+ZoTmSmSSkk85kmShOSTnST5JTQnyfkznJMzJpnKTJk
pMhpJTkycmeSTKZMzJ5IcyYZM8J+SZUhPOZKeTOZlISUkphmcyZM5JZJznD5knkmZlCfmZJYSSyQ
lySeZScJSQssh5OYfJOcmHMmSHmSTMhZM4Z8PkmTPOFk+TJDySeGQsknJJOZMnmZyGZMOc4c0h4Z
OcnMk+YZzM5J0mcpzJLJJPMIbJMmcMk5kzMNw8MpmTOcyeE8mTJSSZ5J5mYWSSZnhLwnYSfJMw5L
DoTCaScmUknkycpM50kz5mhOZKZJKSTzmSZKE5JOdJPklNCfJ+TOckzMmmcpMmSkyGklOTJyZ5JM
pkzMnkhzJhkzwn5JlSE85kp5M5mUhJSSmGZzJkzklknOcPmSeSZmUJ+ZklhJLJCXJJ5lJwlJCyyH
k5h8k5yYcyZIeZJMyFkzhnw+SZM84WT5MkPJJ4ZCySckk5kyeZnIZkw5zhzSHhk5ycyT5hnMzknS
ZynMkskk8whskyZwyTmTMw3DwymZM5zJ4TyZMlJJnknmZhZJJmeEoAAAAE0m//haiBt2TvTk9L/0
sPS49NT1BvVN9afmpWQk49svsQ+GjzQgs0MtABJPklKHJYdCYSUkmTKSTMmTlJnOkn89JZkpkkpJ
DzmSZKE5JOHST5NNJ8n5M5yTMyckOFJkyUmQ0kpyUnJnyTpnMyeSHMmGTDwnySZyE85kpsmczpCa
SUwzOZMmSSSyTJzh8yTzLmUn5mSWEkpJCeSTwwpOEpIWXD5zD5nOTDmTJDySSZJDhM4Z8PSTJnnC
yfJSQ8knIZDkk5JJzJk8zOTpKHOcOaQ8MnDk5kk8kMyZnJOkzlOUksknzJskyZwyE5kzJDZDwymZ
M5z+E85MlJJnkmYSZhySTM8JeHsk+SUoclh0JhJSSZMpJMyZOUmc6Sfz0lmSmSSkkPOZJkoTkk4d
JPk00nyfkznJMzJyQ4UmTJSZDSSnJScmfJOmczJ5IcyYZMPCfJJnITzmSmyZzOkJpJTDM5kyZJJL
JMnOHzJPMuZSfmZJYSSkkJ5JPDCk4SkhZcPnMPmc5MOZMkPJJJkkOEzhnw9JMmecLJ8lJDySchkO
STkknMmTzM5Okoc5w5pDwycOTmSTyQzJmck6TOU5SSySfMmyTJnDITmTMkNkPDKZkznP4TzkyUkm
eSZhJmHJJMzwl4eyT5JShyWHQmElJJkykkzJk5SZzpJ/PSWZKZJKSQ85kmShOSTh0k+TTSfJ+TOc
kzMnJDhSZMlJkNJKclJyZ8k6ZzMnkhzJhkw8J8kmchPOZKbJnM6QmklMMzmTJkkkskyc4fMk8y5l
J+ZklhJKSQnkk8MKThKSFlw+cw+Zzkw5kyQ8kkmSQ4TOGfD0kyZ5wsnyUkPJJyGQ5JOSScyZPMzk
6ShznDmkPDJw5OZJPJDMmZyTpM5TlJLJJ8ybJMmcMhOZMyQ2Q8MpmTOc/hPOTJSSZ5JmEmYckkzP
CXh7JPklKHJYdCYSUkmTKSTMmTlJnOkn89JZkpkkpJDzmSZKE5JOHST5NNJ8n5M5yTMyckOFJkyU
mQ0kpyUnJnyTpnMyeSHMmGTDwnySZyE85kpsmczpCaSUwzOZMmSSSyTJzh8yTzLmUn5mSWEkpJCe
STwwpOEpIWXD5zD5nOTDmTJDySSZJDhM4Z8PSTJnnCyfJSQ8knIZDkk5JJzJk8zOTpKHOcOaQ8Mn
Dk5kk8kMyZnJOkzlOUksknzJskyZwyE5kzJDZDwymZM5z+E85MlJJnkmYSZhySTM8JeHsk+SUocl
h0JhJSSZMpJMyZOUmc6Sfz0lmSmSSkkPOZJkoTkk4dJPk00nyfkznJMzJyQ4UmTJSZDSSnJScmfJ
OmczJ5IcyYZMPCfJJnITzmSmyZzOkJpJTDM5kyZJJLJMnOHzJPMuZSfmZJYSSkkJ5JPDCk4SkhZc
PnMPmc5MOZMkPJJJkkOEzhnw9JMmecLJ8lJDySchkOSTkknMmTzM5Okoc5w5pDwycOTmSTyQzJmc
k6TOU5SSySfMmyTJnDITmTMkNkPDKZkznP4TzkyUkmeSZhJmHJJMzwl4eyT5JShyWHQmElJJkykk
zJk5SZzpJ/PSWZKZJKSQ85kmShOSTh0k+TTSfJ+TOckzMnJDhSZMlJkNJKclJyZ8k6ZzMnkhzJhk
w8J8kmchPOZKbJnM6QmklMMzmTJkkkskyc4fMk8y5lJ+ZklhJKSQnkk8MKThKSFlw+cw+Zzkw5ky
Q8kkmSQ4TOGfD0kyZ5wsnyUkPJJyGQ5JOSScyZPMzk6ShznDmgAAAI9Y//haiBxjTgVyBkkHEgfO
CHsJGQmkCh7mprUiR9Yzsh+Sn03g0wKygAc5OZnzDMmZyTpM5TmSWSSeZNkmTOGScyZmGyHhlMyZ
zkk8J5MmSkkzyTMzMLJMzPCXh7CT4SZhyWHQ4TSTkykk8mTlJnOkmfDOEyZKZJKSTzmSZKE5JOdJ
Pk00J8n5M5yTMyaZykyZKTJpJTkycmZkkymczJ5IcyYZM8J+SZyE85kp5M5mUhNJKYZnMmT5JZJz
nD5knmZmUJ5mZJYSSkkJcklzKThKSFJZDycw+Sc5MOZMkPMklMlnOGfD5JkzzhZPkyQ8knIZCySc
kk5kyeZnIZkw5zhzkPDJzk5mfMMyZnJOkzlOZJZJJ5k2SZM4ZJzJmYbIeGUzJnOSTwnkyZKSTPJM
zMwskzM8JeHsJPhJmHJYdDhNJOTKSTyZOUmc6SZ8M4TJkpkkpJPOZJkoTkk50k+TTQnyfkznJMzJ
pnKTJkpMmklOTJyZmSTKZzMnkhzJhkzwn5JnITzmSnkzmZSE0kphmcyZPklknOcPmSeZmZQnmZkl
hJKSQlySXMpOEpIUlkPJzD5Jzkw5kyQ8ySUyWc4Z8PkmTPOFk+TJDySchkLJJySTmTJ5mchmTDnO
HOQ8MnOTmZ8wzJmck6TOU5klkknmTZJkzhknMmZhsh4ZTMmc5JPCeTJkpJM8kzMzCyTMzwl4ewk+
EmYclh0OE0k5MpJPJk5SZzpJnwzhMmSmSSkk85kmShOSTnST5NNCfJ+TOckzMmmcpMmSkyaSU5Mn
JmZJMpnMyeSHMmGTPCfkmchPOZKeTOZlITSSmGZzJk+SWSc5w+ZJ5mZlCeZmSWEkpJCXJJcyk4Sk
hSWQ8nMPknOTDmTJDzJJTJZzhnw+SZM84WT5MkPJJyGQsknJJOZMnmZyGZMOc4c5Dwyc5OZnzDMm
ZyTpM5TmSWSSeZNkmTOGScyZmGyHhlMyZzkk8J5MmSkkzyTMzMLJMzPCXh7CT4SZhyWHQ4TSTkyk
k8mTlJnOkmfDOEyZKZJKSTzmSZKE5JOdJPk00J8n5M5yTMyaZykyZKTJpJTkycmZkkymczJ5IcyY
ZM8J+SZyE85kp5M5mUhNJKYZnMmT5JZJznD5knmZmUJ5mZJYSSkkJcklzKThKSFJZDycw+Sc5MOZ
MkPMklMlnOGfD5JkzzhZPkyQ8knIZCySckk5kyeZnIZkw5zhzkPDJzk5mfMMyZnJOkzlOZJZJJ5k
2SZM4ZJzJmYbIeGUzJnOSTwnkyZKSTPJMzMwskzM8JeHsJPhJmHJYdDhNJOTKSTyZOUmc6SZ8M4T
JkpkkpJPOZJkoTkk50k+TTQnyfkznJMzJpnKTJkpMmklOTJyZmSTKZzMnkhzJhkzwn5JnITzmSnk
zmZSE0kphmcyZPklknOcPmSeZmZQnmZklhJKSQlySXMpOEpIUlkPJzD5Jzkw5kyQ8ySUyWc4Z8Pk
mTPOFk+TJDySchkLJJySTmTJ5mchmTDnOHOQ8MnOTmZ8wzJmck6TOU5klkknmTZJkzhknMmZhsh4
ZTMmc5JPCeTJkpJM8kzMzCyTMzwl4ewk+EmYclh0OE0k5MpJPJk5SZzpJnwzhMmSmSSkk85kmShO
STnST5NNCfJ+TOckzMmmcpMmSkyaSU5MnJmZJMpnMyeSHMmGTPCfkmchPOZKeTOZlITSSmGZzJk+
SWSc5w+ZJ5mZlCeZmSWEkpJCXJJAAAAAJPr/+FqIHWROBCoDPgJLAVUAW/9i/mj9c+alXyVZ2w+u
Z4AfQkDYAvIABwlJCy4eTmHzOcmHMmSHkkkySFkzhnw+SZM84WT5KSHkk5DIcknJJOZMnmZydJQ5
zhzSHhk4cnMknkhmTM5J0mcpzJLJJ8ybJMmcMhOZMzDZDwymZM5zPhPJkyUkmeSZhJmFkkmZ4S8P
ZJ8kyhyWHQmElJOTKSTMmTlJnOkn89CcyUySUknnMkyUJyScOknyaaT5PyZzkmZk5IcKTJkpMhpJ
TkpOTPknTOZk8kOZMMmeE+STOQnnMlNkzmZSE0kphmcyZMySWSc5w+ZJ5lzKE/MySwklJITySeYU
nCUkLLh5OYfM5yYcyZIeSSTJIWTOGfD5JkzzhZPkpIeSTkMhySckk5kyeZnJ0lDnOHNIeGThycyS
eSGZMzknSZynMksknzJskyZwyE5kzMNkPDKZkznM+E8mTJSSZ5JmEmYWSSZnhLw9knyTKHJYdCYS
Uk5MpJMyZOUmc6Sfz0JzJTJJSSecyTJQnJJw6SfJppPk/JnOSZmTkhwpMmSkyGklOSk5M+SdM5mT
yQ5kwyZ4T5JM5CecyU2TOZlITSSmGZzJkzJJZJznD5knmXMoT8zJLCSUkhPJJ5hScJSQsuHk5h8z
nJhzJkh5JJMkhZM4Z8PkmTPOFk+Skh5JOQyHJJySTmTJ5mcnSUOc4c0h4ZOHJzJJ5IZkzOSdJnKc
ySySfMmyTJnDITmTMw2Q8MpmTOcz4TyZMlJJnkmYSZhZJJmeEvD2SfJMoclh0JhJSTkykkzJk5SZ
zpJ/PQnMlMklJJ5zJMlCcknDpJ8mmk+T8mc5JmZOSHCkyZKTIaSU5KTkz5J0zmZPJDmTDJnhPkkz
kJ5zJTZM5mUhNJKYZnMmTMklknOcPmSeZcyhPzMksJJSSE8knmFJwlJCy4eTmHzOcmHMmSHkkkyS
Fkzhnw+SZM84WT5KSHkk5DIcknJJOZMnmZydJQ5zhzSHhk4cnMknkhmTM5J0mcpzJLJJ8ybJMmcM
hOZMzDZDwymZM5zPhPJkyUkmeSZhJmFkkmZ4S8PZJ8kyhyWHQmElJOTKSTMmTlJnOkn89CcyUySU
knnMkyUJyScOknyaaT5PyZzkmZk5IcKTJkpMhpJTkpOTPknTOZk8kOZMMmeE+STOQnnMlNkzmZSE
0kphmcyZMySWSc5w+ZJ5lzKE/MySwklJITySeYUnCUkLLh5OYfM5yYcyZIeSSTJIWTOGfD5Jkzzh
ZPkpIeSTkMhySckk5kyeZnJ0lDnOHNIeGThycySeSGZMzknSZynMksknzJskyZwyE5kzMNkPDKZk
znM+E8mTJSSZ5JmEmYWSSZnhLw9knyTKHJYdCYSUk5MpJMyZOUmc6Sfz0JzJTJJSSecyTJQnJJw6
SfJppPk/JnOSZmTkhwpMmSkyGklOSk5M+SdM5mTyQ5kwyZ4T5JM5CecyU2TOZlITSSmGZzJkzJJZ
JznD5knmXMoT8zJLCSUkhPJJ5hScJSQsuHk5h8znJhzJkh5JJMkhZM4Z8PkmTPOFk+Skh5JOQyHJ
JySTmTJ5mcnSUOc4c0h4ZOHJzJJ5IZkzOSdJnKcySySfMmyTJnDITmTMw2Q8MpmTOcz4TyZMlJJn
kmYSZhZJJmeEvD2SfJMoclh0JhJSTkykkzJk5SZzpJ/PQnMlMklJJ5zJMlCcknDpJ8mmk+T8mc5J
mZOSHCkyZKTIaSU5KTgAAACnvP/4WogebU71PvWW9gH2gPcQ97L4Y/kj5qR+JlPf+7DPd78dwMJD
YQAEmUyZmTyQ5kwyZ4T8kypCecyU2TOZlISUkphmcyZM5JZJznD5knmZmUJ+ZklhJLJCeSTzKThL
IWXDycw+Sc5MOZMkPMkmSQsmcM+HpJkzzhZPkyQ8knIZCySckk5kyeZnIeTDnOHNIeGThycyT5hn
MzknSZynMkskk8whskyZwyE5kzMNw8MpmTOcyeE8mTJSSZ5JmZmFkkmZ4S8J2SfJMw5LCaEwkpJy
ZSSeTJykznSTPnoTmSmSSkkPOZJkoTkk50k+TTQnyfkznJMzJpJykyZKTIaSU5KTkzySZTJmZPJD
mTDJnhPyTKkJ5zJTZM5mUhJSSmGZzJkzklknOcPmSeZmZQn5mSWEkskJ5JPMpOEshZcPJzD5Jzkw
5kyQ8ySZJCyZwz4ekmTPOFk+TJDySchkLJJySTmTJ5mch5MOc4c0h4ZOHJzJPmGczOSdJnKcySyS
TzCGyTJnDITmTMw3DwymZM5zJ4TyZMlJJnkmZmYWSSZnhLwnZJ8kzDksJoTCSknJlJJ5MnKTOdJM
+ehOZKZJKSQ85kmShOSTnST5NNCfJ+TOckzMmknKTJkpMhpJTkpOTPJJlMmZk8kOZMMmeE/JMqQn
nMlNkzmZSElJKYZnMmTOSWSc5w+ZJ5mZlCfmZJYSSyQnkk8yk4SyFlw8nMPknOTDmTJDzJJkkLJn
DPh6SZM84WT5MkPJJyGQsknJJOZMnmZyHkw5zhzSHhk4cnMk+YZzM5J0mcpzJLJJPMIbJMmcMhOZ
MzDcPDKZkznMnhPJkyUkmeSZmZhZJJmeEvCdknyTMOSwmhMJKScmUknkycpM50kz56E5kpkkpJDz
mSZKE5JOdJPk00J8n5M5yTMyaScpMmSkyGklOSk5M8kmUyZmTyQ5kwyZ4T8kypCecyU2TOZlISUk
phmcyZM5JZJznD5knmZmUJ+ZklhJLJCeSTzKThLIWXDycw+Sc5MOZMkPMkmSQsmcM+HpJkzzhZPk
yQ8knIZCySckk5kyeZnIeTDnOHNIeGThycyT5hnMzknSZynMkskk8whskyZwyE5kzMNw8MpmTOcy
eE8mTJSSZ5JmZmFkkmZ4S8J2SfJMw5LCaEwkpJyZSSeTJykznSTPnoTmSmSSkkPOZJkoTkk50k+T
TQnyfkznJMzJpJykyZKTIaSU5KTkzySZTJmZPJDmTDJnhPyTKkJ5zJTZM5mUhJSSmGZzJkzklknO
cPmSeZmZQn5mSWEkskJ5JPMpOEshZcPJzD5Jzkw5kyQ8ySZJCyZwz4ekmTPOFk+TJDySchkLJJyS
TmTJ5mch5MOc4c0h4ZOHJzJPmGczOSdJnKcySySTzCGyTJnDITmTMw3DwymZM5zJ4TyZMlJJnkmZ
mYWSSZnhLwnZJ8kzDksJoTCSknJlJJ5MnKTOdJM+ehOZKZJKSQ85kmShOSTnST5NNCfJ+TOckzMm
knKTJkpMhpJTkpOTPJJlMmZk8kOZMMmeE/JMqQnnMlNkzmZSElJKYZnMmTOSWSc5w+ZJ5mZlCfmZ
JYSSyQnkk8yk4SyFlw8nMPknOTDmTJDzJJkkLJnDPh6SZM84WT5MkPJJyGQsknJJOZMnmZyHkw5z
hzSHhk4cnMk+YZzM5J0mcpzJLJJPMIbJMmcMhOZMzDcPDKZkznMnhPJkyUkmeSZmZhZJJmeEvCdk
nyTMOSwmAAAAxzv/+DqIH69ICYwKCgpzCsgLCua76fg9f1fdiMbQANCckyhMzJQ8oSnOhJTMh8NJ
koZMoTOTmTkoGwnkPDKZJoaHyTJyZkyTmZ4ZkIhKTJEPDEJoclCUkpmScoZkyTkmFJkoUOHIGk5J
ThLksMlDSGk8yhDwmgYUMOZyZJMpDyWHDyUksnmZQJyZmZSBkoTDSTJSQpQlIYhCRIRkLJ5hZmcK
SYWGTJC4ZmkkpDnCnMLMnJnJwiQlkmklMM8hSFJJ5ycznkzMkpmgWHOBSSkCyFJwsPDM8mFM55PK
HOFCkpMSHJ4ZLCThKcKQ0hyTMKklkIlClJmTnzDSThKSknDwnJMzCMnMzMMThZSHnDoYWGkCsDQJ
oTkmUJmZKHlCU50JKZkPhpMlDJlCZycyclA2E8h4ZTJNDQ+SZOTMmSczPDMhEJSZIh4YhNDkoSkl
MyTlDMmSckwpMlChw5A0nJKcJclhkoaQ0nmUIeE0DChhzOTJJlIeSw4eSklk8zKBAAAAADFX
""")

# AAC-S1: <audio> AAC-LC. a1.aac = 880 Hz 3.0 s
# 44.1 kHz stereo ADTS; a2.m4a = 440 Hz 3.0 s
# 44.1 kHz mono MP4/M4A (<source> child); a3.aac =
# 660 Hz 3.0 s 48 kHz stereo ADTS; bad.aac = AAC
# Main profile ADTS, the refused-codec leg.
# ffmpeg native AAC encoder, base64 below.
AAC = """<!DOCTYPE html>
<html><head><title>Aac Page</title></head>
<body>
<h1>Aac Element</h1>
<audio id="aa" src="a1.aac" controls></audio>
<audio id="ab" controls><source src="a2.m4a"></audio>
<audio id="ac" src="a3.aac" controls></audio>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var aa = document.getElementById("aa");
var ab = document.getElementById("ab");
var ac = document.getElementById("ac");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
console.log("AAC init aaDur=" + f2(aa.duration) +
  " abDur=" + f2(ab.duration) +
  " acDur=" + f2(ac.duration) +
  " ready=" + aa.readyState + "/" + ab.readyState +
  "/" + ac.readyState +
  " paused=" + aa.paused +
  " badReady=" + bad.readyState);
aa.addEventListener("loadedmetadata", function() {
  lm++; console.log("AAC lm aa dur=" + f2(aa.duration));
});
ab.addEventListener("loadedmetadata", function() {
  lm++; console.log("AAC lm ab dur=" + f2(ab.duration));
});
ac.addEventListener("loadedmetadata", function() {
  lm++; console.log("AAC lm ac dur=" + f2(ac.duration));
});
bad.addEventListener("error", function() {
  console.log("AAC bad error ready=" + bad.readyState);
});
aa.addEventListener("timeupdate", function() { tu++; });
aa.addEventListener("play", function() {
  console.log("AAC ev play paused=" + aa.paused);
});
aa.addEventListener("ended", function() {
  console.log("AAC ev ended ct=" + f2(aa.currentTime) +
    " paused=" + aa.paused + " ended=" + aa.ended +
    " tu=" + tu);
  ab.play().then(function() {
    console.log("AAC ab playing paused=" + ab.paused);
  }, function(e) {
    console.log("AAC ab playerr " + e.name);
  });
  setTimeout(function() {
    console.log("AAC ab ct=" + f2(ab.currentTime));
    ab.pause();
    ac.play().then(function() {
      console.log("AAC ac playing paused=" + ac.paused);
    }, function(e) {
      console.log("AAC ac playerr " + e.name);
    });
    setTimeout(function() {
      console.log("AAC ac ct=" + f2(ac.currentTime));
      ac.pause();
      console.log("AAC DONE lm=" + lm);
    }, 900);
  }, 900);
});
setTimeout(function() {
  console.log("AAC start lm=" + lm);
  aa.play().then(function() {
    console.log("AAC aa playing paused=" + aa.paused);
  }, function(e) {
    console.log("AAC playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = aa.currentTime;
    console.log("AAC aa ct1=" + f2(ct1));
    aa.pause();
    setTimeout(function() {
      console.log("AAC aa frozen ct=" +
        f2(aa.currentTime) + " d=" +
        f2(aa.currentTime - ct1));
      aa.currentTime = 2.2;
      console.log("AAC aa seek ct=" +
        f2(aa.currentTime));
      aa.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""

import base64 as _b64aa
A1_AAC = _b64aa.b64decode("""//FQgCp//N4CAExhdmM2Mi4yOC4xMDIAQlYf/////gCUucNIunSqWeN19X0kukknjzzJJOyHhAgt
q2cxZhxLFbatm2sR5q7d9i9F+WwUGauNdxffSboEvBw2rp9BQwN47S37srMOLek+teK8xck7G1rm
rRutsw5ezDmrFcW2bo7WuYsu4thNNUzMU8zFufC3O61u67Xda3da3XbnXbnXbnXa3Xa3da3Xa3Xa
3Xa3Xa3Xa3Xa3Xa3GJKJKJKJKJKtba1trW2tZ1rOmziSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiS
iSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiSiX3n3nySninn3n3n3n3n3n4ooooooooooooooooooooo
oooooooooooooooooopQfk8WnSqWeN19X0kukknjzzJJOweECAAAAAAAAAAAAAAAAAAAAAA4//FQ
gDQ//CFMbP4H/n/n/kTaabrVVIJuVGKO9TZv/T/y6uPDV3Lf1/f240F0//b/1a41Sj1/+3/nrjjR
Sg7e0owDtbBnZ2dtJZ1NitjAjb2QnIgP0hMBH1nTdA159z2G8O6x0baX69Qtijay/VaFsUbHRtZj
n1VTQq5SqUmjKk0SUuJKcf8kJ/VtDBKUJCUqIGBkpw4cmCQaVmGbJKEhNeWuvJfrSs1IRGPEE8Xo
sHgELXDsGmE4XKyMlsfkoUp+ET0lshNBRZScRN2BIHfdYeXM5812xwy++WZfxvEbpm/ZNT0irbXi
LO07h6/0FR5K98lVrPXI9pm2BqVRUKrqW3aGzEBAzEsk0ky8UW5blp3U101kOCjLEn/aibSFCWok
vjV9ySRUqmaaD39UlC10iinaXOKiqoK7V310rrrp3V3kvf26dffxfbu09qynOsjXp3DQLYzJctdu
Pbt3TVtJrkvcyaQYkch2j36Hv0Pfp/6f+XVzh23cvn+v7+3GgJ/+3/q1xqlHr/9v/PXHGigAAYGA
AAAAAAAAAAAAAAAAAABw//FQgCl//CF7D/////8AP9upkFQmhIOndtd5x67/bx/v9TWpddKkXkzi
c0j2osBS327Y3ZXF2LX/dO4frvrP1HHoeuY6+xfJEgFuatjSieSWlKRMPHofsuzcBHt1uZ+9a+pd
rcXfVY4ey/mf7v939r8DjSK96t/O/nffdasRbGy7TtOU/U7bKkuPerffejcax0tjZc52nacTGkjS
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""")
A2_M4A = _b64aa.b64decode("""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
AAAAAAAAAAAAAAAAAAAAAAAAAgAABDF0cmFrAAAAXHRraGQAAAADAAAAAAAAAAAAAAABAAAAAAAA
C7gAAAAAAAAAAAAAAAEBAAAAAAEAAAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAABAAAAAAAAA
AAAAAAAAAAAkZWR0cwAAABxlbHN0AAAAAAAAAAEAAAu4AAAEAAABAAAAAAOpbWRpYQAAACBtZGhk
AAAAAAAAAAAAAAAAAACsRAACCMxVxAAAAAAALWhkbHIAAAAAAAAAAHNvdW4AAAAAAAAAAAAAAABT
b3VuZEhhbmRsZXIAAAADVG1pbmYAAAAQc21oZAAAAAAAAAAAAAAAJGRpbmYAAAAcZHJlZgAAAAAA
AAABAAAADHVybCAAAAABAAADGHN0YmwAAABqc3RzZAAAAAAAAAABAAAAWm1wNGEAAAAAAAAAAQAA
AAAAAAAAAAEAEAAAAACsRAAAAAAANmVzZHMAAAAAA4CAgCUAAQAEgICAF0AVAAAAAAD9EgAA/RIF
gICABRIIVuUABoCAgAECAAAAIHN0dHMAAAAAAAAAAgAAAIIAAAQAAAAAAQAAAMwAAAAcc3RzYwAA
AAAAAAABAAAAAQAAAIMAAAABAAACIHN0c3oAAAAAAAAAAAAAAIMAAAEYAAABFgAAALMAAACzAAAA
qQAAAN0AAACrAAAAoQAAANgAAACpAAAAxwAAAOYAAACtAAAAnQAAAMcAAACqAAAAvQAAANoAAADH
AAAAvQAAAK0AAAChAAAAtwAAANQAAACfAAAAywAAAK8AAACtAAAAswAAAOgAAAClAAAAmgAAAOAA
AADKAAAAqAAAALkAAADkAAAAlgAAANMAAACqAAAAnAAAANAAAADOAAAAyAAAAKgAAADEAAAAvgAA
AKcAAACqAAAAyQAAALAAAADPAAAApQAAAMYAAAC2AAAAqgAAAOUAAACwAAAAuwAAAJsAAADWAAAA
uQAAAKQAAACoAAAA4QAAALUAAADRAAAAoAAAAKgAAADaAAAAqAAAAK4AAADLAAAAqwAAALEAAADM
AAAAqAAAANUAAAC8AAAAqwAAAMIAAADFAAAAqwAAALUAAACrAAAA6wAAAKwAAAC/AAAAnQAAAK8A
AAC7AAAAuAAAALUAAAC/AAAA3wAAAMYAAACtAAAArAAAANIAAAC7AAAAuAAAALQAAACrAAAA1gAA
ALcAAACtAAAAtwAAAMwAAACwAAAAwQAAAK0AAAC5AAAAyAAAAL8AAACvAAAAtAAAALUAAADGAAAA
ywAAAKcAAACtAAAAuAAAAMkAAAC9AAAAvwAAAMIAAACrAAAAvwAAALEAAAD+AAAABQAAABRzdGNv
AAAAAAAAAAEAAAAsAAAAGnNncGQBAAAAcm9sbAAAAAIAAAAB//8AAAAcc2JncAAAAAByb2xsAAAA
AQAAAIMAAAABAAAAYnVkdGEAAABabWV0YQAAAAAAAAAhaGRscgAAAAAAAAAAbWRpcmFwcGwAAAAA
AAAAAAAAAAAtaWxzdAAAACWpdG9vAAAAHWRhdGEAAAABAAAAAExhdmY2Mi4xMi4xMDI=""")
A3_AAC = _b64aa.b64decode("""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
s5AAB8D3HwPcZhoGYaBmGgZhoHA=""")
H1_AAC = _b64aa.b64decode("""//FcgBcioCEhRQAUUAFG7d4AIQAAAAAADgwAAYAN8WIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLz/8VyAGSKYIUvMgA////8EiHlyozvHbwUH6yTM1/H7fz99VKN6BFZLW1Wt
AVdAufWgJ//kwBJiETRAJw0VAog033j+QvXIfGFWBCMA/tfFc1zVVVVXMWVS468gr3pgTyVXmBz5
4oyi157oaBKZJmNMEYy2CPOw4JRmbOV23l9OfOKhcNWPhPuz4W0dM4traC2UN7veigXLq6oU1Fbz
r8uSGs6PdMyTi8ivbI3ADwPA8DxFZLW1WtAVdAufWgJq0hcAAAAAAAAAAOD/8VyAFkKcIXnP///8
AAi6TbzCDlDWGsrPGzWur12LXKMPD5Fi1atVIKDJttW1TyoNjZdp7V7VxWGvVzdxfbvWvqXdVlPd
y+c5VB+lIgERIYilZF8YizKk0enyWDbU0bkpTp31n6j2rxb67o2GnLm427W7q/JcXU08yLuHtXtX
unRqyUiYmpqampMWah7hmB9C1yjDw+3hmleSSI7UAAAOKgAAAAgWGAAAAAAAYGAAwAAc//FcgBaC
oCEZyAD+PCAIMFoSxAwQgk9d4/kKFgYHGBgZnvkiLZEfAHxcJ+8ppPJlWiwYBiB9A3gmmWP3CAAA
AAGMAAAAAMABgAAG9ZEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
Wlpe//FcgBcioCEZyAD+OCCIQFoSxAURAUQgUQgM8c4/cgxllllll9F2EExSHmboePvlvQW0bZYQ
gqJgQBiB9A3gOkIBAAAAABaMAAGMABgAG9aEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaXj/8VyAF0KgIRnIAH/gAAhwYg7EFnhsHvPeBtTToIgHjJDt30tJezrp
LGtaxgyA+gbtIXCAAAAAAAABgAMAAA3tYhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLz/8VyAF0KgIRnIAH/gAAiAYY7EFnhgNZra
3yldFtLl5LZ/aAh2DDEIsFumBkB9A3aQqAAAAAAAYAAGAAwABvbBClpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VyAF0KgIRnI
AP+8IAgwWhLEBRCBhCCT1zj9wwDAwMwDAzj3IxI+pJeRPhYQ+O0ohqSLJQIkRiB9A3aQuAAAAAAA
AADAAYAABvYBClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWl7/8VyAFyKgIRnIAP44IAgwWhLEDBCCT1s+4XNMlmmS/dOPycTXk/f/xKI/eGYR5KWNFxbA
MQPoG7SFQAAAAAADAAAwAGAAN7EIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS8P/xXIAXQqAhGcgAfOAACHBhjsQWeAGq1dz8ZndxMfdifg38jRH4
F6Ijl58QFDID6Bu0hcAAAAAAAAAGAAwAADe1CFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8P/xXIAXQqAhGcgA/OAACIBhDsQWeKoA
8Hnv3XJMq8nI83+uhPzJgidt7EOGQH0DeCbvABCAAAAAAAXuMAAGMABgAAb2cQpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXv/xXIAXQqAh
GcgA/L4gCEBZDsYHEIEEIJPFHwAKLuiiEPnHmfQkZ3DyPyX+eZP8hFkn1ZdVK5SBmGIH0DdpC4AA
AAAAAAAMABgAAG9eEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWl4P/xXIAXIqAhGcgA/jggiEBaEsQGEIFEIFEIDPHJ+EDqlBsQYG43KACDeEkPUnzUJfTC
sS4QqHngqIgRBiB9A3aQqAAAAAAAYAAGAAwABvWxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpe//FcgBdCoCEZyAB8wAAIgGGOxBZ4cg1mtrfbVwCoODkMx8zC
XK6xJiVMwMgPoG7SFwAAAAAAAAAYADAAAN7YIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA//FcgBdCoCEZyAB84AAIcGIOxBZ4
UD3nvBmrJ2QSN0cl41/A4Q+LOPIaSK7RAyA+gbtIVAAAAAAAMAADAAYAA3tQhS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0v//FcgBdC
oCEZyAD+OiCIQFkSxAURAUQgUQgM8eO3+xBQaiiiiihFlYZLnekoDzXLFxcUFoxsLgRBiB9A3aQu
AAAAAAAAADAAYAABvXhClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpcH//FcgBcioCEZyAD+MCAIMFoSxAUQgYQgk9cn6hk0EhMISEhMpkJq5ST89fX4j83s
GR3UB0Ch6xmGIH0DeA6QqAAAAAAGGAABgAMAAAb1wQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VyAF0KgIRnIAH7AAAiAYg7EFnID3bbva+Lx2JO/iwnA
/RsRvbe6bOnGhkB9A3aQuAAAAAAAAADAAYAABvbBClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VyAF0KgIRnIAP68IAgwWhLE
BCEBhCCT13j/FBjVAwOMDAwPvkiHbEe8/HIn7knk8gZaLD98rmAMAxA+gbtIVAAAAAACGAABgAMA
A3rohS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS//8VyA
F0KgIRnIAP44IIhAWhLEBRCBhCBRCAzxs+6B1Syyyy/5YwIRY5D4JdQJfgGBQXK4/XlIEwIAxA+g
btIXAAAAAAAAABgAMAAA3rohS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS8D/8VyAFyKgIRnIAHxAAAhwYQ7EFnqgCcH2fKdCECcrIeG/sQS+E2EJZuA1jBkB
9A3gm7wAQgAAAAAAF7jAABjAAYAAG9lEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeP/xXIAXQqAhGcgAfsAACIBhjsQWeFA1mtrfbV0i0ukk
th+Cgh1nIEIkZumBkB9A3aQuAAAAAAGAAAwAGAABvaxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXB//xXIAXQqAhGcgA/r4giDBa
EsQmAwhAohAZ68AfzSBYYGBmAYkPctEja8l4++JZD41TCGnKslAAfts9iJECAMQPoG7SFQAAAAAA
DAAAwAGAAN6wIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwP/x
XIAXQqAhGcgA/jggCDBZDsYGEIFEIJPVHwAoooooLOnnj1MnP4CT+TvytI/kUpkesIqhVLsMAxA+
gbtIXAAAAAAAAABgAMAAA3r4hS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tL//xXIAXIqAhGcgAf8AACHBhjsQWeHuDVau5+M7XrfLE9N7HI9GhEYIEABkB
9A3aQqAAAAAAEMAADAAYABvbBClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4//FcgBdCoCEZyAB/4AAIcGIOxBZ4AtuvdF6jnVxE
PeiPe/yVE/c+jJ5GfEhwyA+gbtIXAAAAAAAAABgAMAAA3tQhS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA//FcgBdCoCEZyAD/uiAI
MFoSxAUQgYQgk9bPuGMsoHijR/cepSMPcEffXx+J/dagT5Id/LyoQIDED6Bu0hUAAAAAAAwAAMAB
gADeviFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA
//FcgBdCoCEZyAD+MCAIMFoSxBY9dglNgwNiDIjfShBWxIed/iuS+bM0luSuMsMQPoG7SFwAAAAA
AAAAYADAAAN7SIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0v//FcgBdCoCEZyAB+wAAIgGGOxBZ4dg1mtrfLeaVBtiGY+OBLlc8kwyMA
yA+gbtIVAAAAAAAMAADAAYAA3tohS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA//FcgBcioCEZyAB+4AAIcGIOxBZ4YD3nvBmr
J2KSFzIl4D+2BD3xhyGUhO0QMgPoG7SFwAAAAAAAAAYADAAAN7SIUtLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vD/8VyAF0KgIRnIAP44
IIhAWhLEBRCBhCBRCAzxh9IMHmmmmm+7aKJSsYS+K/pQh+Ix2AdCj1cXsiaAIgxA+gbwPd4AIQAA
AAAAC0YAAMYADAAN6wIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLz/8VyAF0KgIRnIAP48IIgwWhLEDBCBRCAz1zT9YHyCQmEJCQmUwk0cPJ+VfnmR+S1kjrlugUGY
CAMQPoG7SFwAAAAAAAAAYADAAAN6+IUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS//8VyAF0KgIRnIAH7gAAiAYg7EFnID3bt3tfFruJP/iwnjP0aEeJ7c
iizJBoZAfQN2kKgAAAAABDAAAwAGAAb2sQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VyAFyKgIRnIAP6+IIgwWhLEBCEBhCBR
CAz1h96kDsAYHGBgfwOTWEYHaiPs78axP7A50nxWZPR8r98v2wMYAIgxA+gbtIXAAAAAAAAABgAM
AAA3qghS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8P/xXIAXQqAhGcgA
/jwgiEBaDsYMEIFEIDN0cQKeWWX0Vy94muXCGHlEPvz14l+7gNFeSeg5qUmBAGIH0DdpCoAAAAAA
BgAAYADAAG9eEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWl4P/xXIAXQqAhGcgAf0AACHBhDsQWeq7AbAfZ8tqYJlyHGvZhLxXCJUgJywyA+gbtIXAAAAAA
DAAAYADAAA3tohS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0vP/xXIAXQqAhGcgAfsAACIBhjsQWeAGs1tb7aumVt2YlqPxhEOlZ
shClwkwMgPoG7SFQAAAAAADAAAwAGAAN7YIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vP/xXIAXIqAhGcgA/rwgiDBaEsQEQIHE
IFEIDPWz8VBgeDAzAMDNOScUlA5YS9mfY4h9fsIQ4rAhpws8uZECAMQPoG7SFwAAAAAAAAAYADAA
AN6uIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA//FcgBdCoCEZ
yAD+MCAIQFkSxAUQgYQgk8eqf4BYooooXRAyY5xPwh3Qj8EBVjmFQoNkTAMQPoG7SFQAAAAAAhgA
AYADAAN7GIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0v//FcgBdCoCEZyAB+wAAIcGGOxBZ4YDVau5+MzuYmDnBPtv3QI+y8SRxkNyChkB9A3aQu
AAAAAAAAADAAYAABvahClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpcH//FcgBdCoCEZyAB+wAAIgGIOxBZyA9227xPUc6wyIvEBHwN+
fQn792ZPK1pGHDID6BvBN3gAhAAAAAAAL3GAADGAAwAAN7IIUtLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLw//FcgBcioCEZyAD+uCAIMFoSxBY9
c7CWVGB4o0fGcykS44j4p9Nk/iC/H+gWiwxA+gbtIXAAAAAAAAABgAMAAA3tAhS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLz/8VyAF0Kg
IRnIAP46IAgwWhLEBhCBRCCT1s+4Y15QaVEDfc5MAQhcJIe7vmuS+4FclyBUPPFVERiB9A3aQqAA
AAAAAYAAGAAwABvXxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaXj/8VyAF0KgIRnIAH3AAAiAYY7EFnhyDWa2t8WrgFocFIbD5gEutVSURKmYGQH0DdpC
4AAAAAAYAADAAYAAG9sEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaXj/8VyAF0KgIRnIAH3gAAhwYY7EFnhsGs1t58cnYeduQEus
fU4h6kwBDDOYRAyA+gbtIVAAAAAAAMAADAAYAA3tYhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLz/8VyAFyKgIRnIAPw8IAhAWQ7G
BREBRCCTxR8AC6KKKC1x946aJT9OS+U3wkIfkmkkOtjpF4L2FhoGIH0DdpC4AAAAAAAAAMABgAAG
9dEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXv/xXIAX
QqAhGcgA/jwgiDBaEsQMEIFEIDPXJ+AXUCQmEJCQmUxk2ccJ+jvpyR+gl4jwBroOggBAGIH0DdpC
oAAAAAABgAAYADAAG9fEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpeP/xXIAXQqAhGcgAfsAACIBhjsQWeGA1Wrq/a8dLP/MieC+1xHgOHIlhNw0MgPoG
7SFwAAAAAAAAAYADAAAN7YIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vP/xXIAXQqAhGcgAfuAACHBgjsQWesoGtL0+DykiDfEe
0/Jon7FpE8WhiHDID6Bu0hUAAAAAAAwAAMABgADe2CFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwP/xXIAXIqAhGcgA/j4giEBZ
DsYMEIFEIDOx5gQIoooly94eatqW8R+v1WX/1kUP4h/HmpSYEAYgfQN2kLgAAAAAAAAAwAGAAAb2
AQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpe//Fc
gBdCoCEZyAB9wAAIcGEOxBZ6z0A2A+zjXlaWSGs8XkupHsaGOAZAfQN4Hu8AEIAAAAAABaMAAGMA
BgAG9rEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpe//FcgBdCoCEZyAB+wAAIgGGOxBZ4AazW1vtq6ZP3ZyWO/GMQ4xnCCZkJMDID
6Bu0hcAAAAAAAAAGAAwAADe2CFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLw//FcgBdCoCEZyAD+uCCIMFoSxARAgcQgUQgM9b7f
6UGFYMDIAwM05wYkDPEu1+8SHsiKQxgkpQJD0yIEAYgfQN2kKgAAAAABDAAAwAGAAb1oQpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpcH//FcgBdCoCEZyAD+OiAI
QFkOxgURAUQgk8UfAKBRRRQWuPPHTZOfoyfyo+BRH8lEcj1wdIPBewsLjED6Bu0hcAAAAAAAAAGA
AwAADevCFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8
//FcgBcioCEZyAB9wAAIcGIOxBZ4YD3XuhOqZ3MTDzUn3r7fEfc2II5GE7BQyA+gbtIVAAAAAAAM
AADAAYAA3tIhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS8D/8VyAF0KgIRnIAH3gAAiAYY7EFnhsGq1dX4nXIrd4wR3n0kJ9wuE5DVI0
MgPoG7SFwAAAAAAAAAYADAAAN7YIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vD/8VyAF0KgIRnIAP2+IAgwWhLEBxCBBCCT1v0/
yGMqMDlAwPjNG5NsEejeKyfoE1j4A8WCBAYgfQN2kKgAAAAAAGAABgAMAAb2IQpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VyAF0KgIRnIAP44
IAhAYg7EDBCCXjnb+RKilRIuN5kIFxhDxV6SJfEN2BaBXLBEYgfQN2kLgAAAAABgAAMABgAAb2YQ
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
peD/8VyAFyKgIRnIAH7AAAhwYY7EFnpsGs1tb4tXAro4sQ4Z9GSXhG4SmsUzAyA+gbtIVAAAAAAA
MAADAAYAA3tYhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tL//xXIAXQqAhGcgAfOAACHBhjsQWeGA1mtvPjk7GJA5yS7R91SHsPFEM
XDcogZAfQN2kLgAAAAAAAAAwAGAAAb2oQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXB//xXIAXQqAhGcgA/DwgCDBZDsYFEIGEIJPV
HwFFFFFFBZw+8d3Ep+3JfKH47EPyOTyHWjUi8F7BoGIH0DeCbvABCAAAAAAAXuMAAGMABgAAb1kQ
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4P/xXIAXQqAhGcgA
/jggCDBaEsQMEIJPWz7jCocCcAkJ0zJ5CcDlJP2f9gSP2DwZHi0CGHS0BiB9A3aQuAAAAAAAAADA
AYAABvYhClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaXv/xXIAXIqAhGcgAfsAACIBhjsQWeAGq1dX7Wu2Wn2Ynr/xgEesZsjElwg0MgPoG7SFQAAAA
AADAAAwAGAAN7WIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS8//FcgBdCoCEZyAB+4AAIcGEOxBZ6ADwT+/3KJyJ+fkfJn3zJ/ITG
E9XEgw4ZAfQN2kLgAAAAABgAAMABgAAb2sQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4//FcgBdCoCEZyAD+PCCIQFoSxAURAUQg
UQgM8YfRBjLLLLLL/lipGU8j8XeTWf+JaZ+h1cvKqVEwIAxA+gbtIVAAAAAAAMAADAAYAA3rohS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8//FcgBpClCEZ
1IXlDAcQjRRzQdvJLtgGLXKUhCL75zY08Z/g/v/7+LfwCAiECDswEV+xkwiJjF+/mLXn3D1zZizr
/7n9/5rdXSH/DHgPtEVwcBMhyaEY/L6kQAshCwRDU9+J9LNY9PLX9D+IQQLnTv/O4CYQfe6Twz1j
8hzQ+LD7j7X2fG9gdweubMfFh+t/k+a3/InGnamzH5E9J0kUKWIIAUQ9sQAWh7YgAtD24ABw9cBh
x67GHHogDMD6FrlKQhFu0hcAAAAAAIAADAAYAADg//FcgBQioCEZ1GWsBMMhAaAkMFGFZ3Dlm3un
+hxw1dgzB4gAAPigUZUQ1ojIqeRmTCMmHZqbqQShSSU2aSMP0LyUiVJFjCKz1iH1LK5yaQ6CKKK7
iDY9fhT5qHPuIcgbywChHwEkEGz6Dv61zQGIH0NXYMweIAAD4oFGVENvBtKRTQ0AAAAAAHqkpIDA
AAAAAYAA2CFLS0tLS0tLS0tLS8A=
""")
H2_AAC = _b64aa.b64decode("""//FcQBFidAFAIoCjbu8AAQAAAAAAAEqAAAb2EQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXv/xXEARYnQBQEKAo3g+gQAAAAAAOHLMixHjr0AAhzj/
4AAG9YEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VxAFqJI
ARKXmNhzdXXUYu6LBpPQ1KkPz9n+67lJ7k1pFWmVZLWxA10C59dAiTXAIEdYf/ZnwicCMTnUSc6H
dRiEKKQeb+x+Q/kOR0ttttttqAP+issztOWrqDdB7dPWw5QR2+dO8AH7ZPG5pzRF9kyEK2VQpsHP
lJ0/8pMm/zqVTg0uzYQbLBa1gDOxSeO6Db/VSMBl9QFSUWe/fdvBtAoAAAAAADlmRYjx16AAQ5x/
8AA4//FcQBJiQAEa863wYhg8zo5+26Dq/PEqlFrnE8B8fGoUooIqe429a+pevYVCfgad5h5h/ukQ
kItpkMNvCQohIYftWXk+UfkSIBkXgI64xLEDx8b5r+tzdMS0tmpqfZ3M0mCq22222NSKWFllkkJj
/Hw2M+gDeHaLySRVQAAB0qgAAAA4HYWOM//29QAB/bj/4AAH//FcQA2CYAEKM5E2UVgMQgQSgEHO
PfYB8H3EiAid7NMDr3bdshtzOEZ/hWU6SU0AA3nokdpLhvjAhkbOYAAFwuAExckFwAxABYJBoDeH
6Sx/UAAAAAD4JckT+p4/m/rsD19ItRiTv8AAAABw//FcQA9CcAEMM4SMWym8CCUAhfOVnuAfuaIE
FixriQ6zI7rPQ4icjQEupeIMqVKqEAAM6LJnhE+G+ZyOQwe4QAJ+iCgAVJlwBQBMAJABUKBMNWgT
sAAAAAHEYABvDRClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeD/8VxAEYJwAQwzlTZRKBRGCBCA
RCAQnOD7APr6AIA8pdygmUhDrPgsj4062THH3qWAADcsSYQ8G7IlxovAiwBgMIisFAJBcNOgXsAA
AAAYRgG8qEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaXB//xXEARYnABDDONNlEoMEQCEIBEIBDGHyAdfiQLk/Z/s3MlE8zPJe0uGEGptYC4sAN6
KJTYZLwz51Icgw3pBQAiIBMDOBtDCGnQL2AAAAAAjADeUCFLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8D/8VxAEWJwAQwzjTZReAhEAhGAQZs8WAh9
wgWCxa/gbR0AR2tAh9GOdEqMGhFzUoDXqu2kyY8nufqGRwvHKhIAAgEwAiIqgCARC4G0IgqFQgGr
QL2AAAAAM5GAA3j4hS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0v
//FcQBGCcAEKM5E2UzgMQgoQgMMbs/vUB/s4Bi7y6S4cG+bPWbyXkzzgT5Pq7pG+ygAAbliFIcB2
pLFGkIAB44uQKgadAvYAAAAAJGAN5cIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLz/8VxAEWJwAQwzlTZRKBRECRCARCAQm6PtoBx8ICgT
53nlnGe8hhGzuCHrb4Lkl6Dyw8aAD99EsfFJe5fQZDwriKwOuAGY0CJYCoA3iO7wABOwAAAAAbT4
JckT+p4/m/rsD17FqMSCv8AAAABvDhClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXg//FcQBFi
cAEKM40WYSgUQgMQgYRgEG6P4APv9LgWHlPXkUa+R5WyBPBdyk2WnNAAM/NulhG54lJwq9LgALkx
cYgAqEgiGnQLUAAAAAAjADeViFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS8P/xXEARgnABDDONNlEoFEYGEoBBunuAOPwEQXG11M/vP3rUTj8X
JdM9jZAyVlCGgDOuAEKMoh4w9gEuXZT70WAJlwWAJgBIALBQJhp0CzAAAAAAkYA3kwhS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLw//FcQBFicAEOM4CI
WygRQgURAYSAEQgFW6fPsPPCwHwzX0AY79IUssR+RfyGJyNpMplcQAHpYlrRkvlD08h6BjypAeFd
4wlBEEguAFAJBcNOgWYAAAAABGAG8hEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaXv/xXEARYnABCjOVNlFYHEgBEIBBzWz9AH7nwFkDAL56c2p0S8EnzfkRLpOn
yAKrigADOQ51IRzvUCdWPGYADCEwAwFwAwgBnA2hMNOgWYAAAAABGAG8lEKWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlwf/8VxAEYJwAQwzjTZRaCBGAQ2o
+wB5PuDQLl9PvWNssTIEfUUOZ1f4LygA3zQguMQ5N6VJZ/GcxFgCAXACJQsG0IgsGcMAadAu4AAA
AAhGAN5WIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLwP/xXEARYnABDDONNlEoFEoEEYBEIBCbH8KA+vuESCxb63ww+yVuWT8ZcCIjPqcoAAFO
i4RPqGRx7t9QlACJAFQBEBEAKhBYIhp0C7gAAAADCMA3lAhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vD/8VxAEWJwAQwzjTZRWChCARCAQpsfkB9H
wIGUex8x2pRBSPYvKhDw13UkGZqAsAAzapGGwj1XxKT3Vfm8sAZgmAGgsEVQgGnQLuAAAAAAjADe
UiFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA
//FcQBGCcAEMM40WY3gYRgEJvKz9h/sDgARYuS+09v2XpyFvDkg1CeY47PrFcAADeQT4Mh5U/gKk
uhegiQKQwBL0apUAMAgACoqAFgyhoDToFmAAAAAARgBvIhClpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeD/8VxAEWJwAQwzjTZRKBRCChGAQxt74Ae33NCw6T5z
q+996itPUkpXjyULKkYAAZkcnIIT7z1kjw6R1iUAJlyQAVCgZg06BZgAAAAAEYAbywQpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4//FcQBFi
cAEMM40WYSgUSgISgEQgEMbPyAfr7BAgDneFIjhCyQhZUjzPv+Dzo1HAAMkkjECR67zgnvoWwywB
gJiAALhMLgBcAKASC4bxLd4AAkwAAAAANj4LckT+p4/m/rsD19BrUCEgr/AAAAAN4YIUtLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0vP/xXEARgnABCjONNlEoFEQGEICEYBBvD7AHx9FguX9l+JuRsTwW
VJeWu/kCzujhAAGf/zK0klkfWRCdkdWAAMJgJQJgSACwbQmGnQLMAAAAAAjADeUCFLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8//FcQBFicAEMM5U2
UXgYQgEQgERvePtQD+T2AQEgxzR1xMSPkhVaR7ljv/PJJYABlfkzjJ8O6URyMbCQAGAJgBhBUAQG
0DOANOgWYAAAAAQjAG8oEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWl4P/xXEARYnABDDONNlMoFEIGEoBEIBDGH7GQP8dSCAZvm/D2frV/JViE/DNy
xQ/jlAAAhlVRHm9+z9TqcsAd0gCpAAIgBnA2hENOgWYAAAAABGAG8oEKWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VxAEWJwAQ4zhTZTKBREBxGA
RCAQZR9gD9ehAqMf7bCNCOGxZDzf2MkaTvg8AAb5sSZGJct9IkNHi+YCgB4hEkAgAFgKhANOgWYA
AAAABGAG8pEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpe//FcQBGCcAEMM402USgURgYSgENqP0APv9AWLEvczyHGSj5En07ueVZlJigAGc9kytJ8
E8bEcZaxEABoMwKgEQAqAFQsEQ06BZgAAAAAEYAbysQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXj/8VxAEWJwAQwzjTZQIoQKIgSIQCIQCDdP
nsr/y8dFi49hsavvfeoMg4YhgOqSdGSAAACCVFEP6PX4YyX7IepEuLL/lX1jQSGUCgZg06BZgAAA
AAEYAbyQQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpcH
//FcQBFicAEKM40WYVggRgEQgEHNd8P61YPwfcRYZiX2Tfa2sjhHGpDN+eSOE5DJ7ToAAGyUSIEl
veYkMPBmAABcLgBMC4AUAkFw06BZgAAAAAEYAbyUQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXB//xXEARgnABDDONNlF4GEYBDaj7AH0ewEiCxq6XpOr9
5n8TsaQl4l8WEBVtNCAAMv/uV5JPH+siM3I6tAAYQmAGAFQBMSACoUCYadAswAAAAACMAN5OIUtL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA//FcQBFi
cAEMM5U2UXgQRgEQgEG6H9AH8n0AhAgFeRxUEypIeDe7keX53Bwx6WAADcqQpDgeuJYskhAAMARA
DCIrACAC4AUAzhcNOgWYAAAAABGAG8mEKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpeP/xXEARYnABDDONNlEoMEoBEIBDah+QHt+IIBPT/ZuWssn4mskv
N8mgDfyriwA3IxKQQl3nrBDh0jrAoAREAmAEQAzgbQwhvEt3gACTAAAAAA4+C3JE/qeP5v67A9fQ
a0WCiCv8AAAAA3iQhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS//8VxAEYJwAQwzhTZR
YBREAhGAQZR/YQPwfcJICxbHt/kPBGGkhzfFfbo8LAAM5DPoyMbsZM0qBgAIBMAIiIiFwNoAaQqE
A06BZgAAAAAEYAbysQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaXv/xXEARYnABDDONNlNoIEIBEIBCb3T53UB/loBoXL/zLz/o3Rj/JV8gT6Fy
PILY/KAANrwgcZDiHRyWSi4UABLxxeoAQBYKgWCIadAswAAAAACMAN5MIUtLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8D/8VxAEWJwAQozgGhrKJQKIQUI
QG2x77APv7BB3HHAnXParBGFoyHMPFeDVpAGAABvVNMJeDtOQ40PfBQAzGgkBp0CzAAAAAAIwA3m
AhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS8//FcQBGCcAEKM402UShARgEHdPfkA+vwDKP1maT3zOTMiRN3Su5iE0AAz80iJRHY+Eie
Bp0+AAuUACoSAGnQLMAAAAAAjADeaCFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8D/8VxAEWJwAQwzjTZRKBRKBhGAQbp7+hA/
H3CILjS6nO96eJmtEtry6tHtoAADeQZ0IQ1PbSVyZTwACZcoWAExIALBQJoGnQLMAAAAAAjADeVi
FLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8
//FcQBFicAEMM402UTAQRAUQgMQgEQgEMZt4wB9fBJBYn5b9rJ0xSJDF6Ij4s7ITFJ1CWAACnRcw
n4PypHjYN8lADBEYSgRCgEguGnQLMAAAAAAjADeSiFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8P/xXEARgnABCjONNlEoFEIIEYBEIBBzVPkA+vaLDKPJ
9/Z6tVxPHTiXpbhZBKe9lwABngJGNAI9r8sE+DYDsMsAYSCgRADOBtCYadAswAAAAACMAN5OIUtL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA//FcQBFi
cAEMM402USgUQggSgEKyj5UB5+5oFxy/A2jJBHNuIe2c0SaDvReUAM//mTJJDL+sSVLI6uAAQIgQ
ADaAFgzhgDToFmAAAAAARgBvKhClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWl4P/xXEARYnABDDOFNlMoFEYGEYBEIBDYfsAfv0RYWLY84fZKvZJ+
HuVkRP3eUAAZJZOIEn17mZHfwdglADxyAKgEQAqBYIhp0CzAAAAAAIwA3lQhS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8D/8VxAEYJwAQwzjTZR
KBRCChCARCAQVsfoA+vpoTL+x+wapWAiPQPPhDqfcMrS6QLAAMr0jDER6z0MnvImyywBmNBYDEEA
3iO7wABJgAAAAAcfBLkif1PH839dgevYtQCiCv8AAAABvFBClpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaXB//xXEARYnABDDONNlNYDEIGEYBDG3vQB+poSWFyW48+1vfe+YyR9sT23mSt
cA6zQAGf/y6pJLA+tCEXI64AAl6MKgBgFxiADgEguGnQLMAAAAAAjADeSiFLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8D/8VxAEWJwAQwzjTZQIoQKJQEJ
wCE5x7mH78BAWLD6TudX3vvWom7gxLj3pK6MQ6hAADNrk4ayfWPEJHd1ubSl8RclBUATC4AAmAEg
AqFAmGnQLMAAAAAAjADeQCFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0vA//FcQBGCcAEMM402USgUQgMQgMSAEQgEMbH2AfX0hADneFIokBDmPkUj3zwXnehm0cAA
G7Yswj4N2BPjReBlgDAYRcYAAuAFAJBcNOgWYAAAAABGAG8mEKWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeD/8VxAEWJwAQwzjTZRKBRGBRMAQbo/qoD/
HsWQFy/u/s3FYnGiEuja3IBI+KAAN5BkIRLFc7ISobsAAYTASJBMAJgBIIAsG0Jhp0CzAAAAAAIw
A3lAhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0v
//FcQBFicAEMM402UWggRgEGYf2H/mH6H3BFixl9n+M2h4oiAR5QfYegFgABp/98n+2P/AAEfwcf
P4jmdFkkAQCYARBUNoAVDOEA06BZgAAAAAEYAbyUQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXB//xXEARgnABDDOVNlE4DEIIEYBEIBExs+wB5fcXAgJz
PB8pjHYVeSxtMn6R42RSzvdcAAUoURSIeNcqS5iDnIsARFSAEQAqBYIhp0CzAAAAAAIwA3lAhS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0v//FcQBFi
cAEOM402USgUQgMQgQRgEQgEFYfkA+/tCQXLex+ybQ/CNjHkPEfbSQpWoBgADeeiUFpLpfjMhtLO
zCgBmIiACAAWAqEA06BZgAAAAAEYAbyUQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaXB//xXEARYnABDDOVNlEoFEYFEwBDGPfYB9fBZAJBXE4KL4rZKHoy
fN/FOC1ZDFAAM/ZyvEJ5Pz2Rn4fPIADQZgVDQAEQAxABUJADToFmAAAAAARgBvJxClpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl7/8VxAEWJwAQwzjTZR
KBRGBhKAQbp87APj7kLC49h1M/e+9ZTvnMheFq4pMjAADZIIRAEOwctJcAgbCLAEy4LAEwAygBYK
ADToFmAAAAAARgBvKRClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaXg//FcQBGCcAEMM4SMWyicBiEBiEBiQAiEAgzHyAOn3LAUKRLFJLFhXukhP35H
u/n7O+FvEcAAfaxKmwl4+8UkOa1/aCgBcUJi4mCQXACgEguG8R3eAAJMAAAAADj4JckT+p4/m/rs
D16WtRiTv8AAAAAN4UIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLz/8VxAEWJwAQ4zjTZRWChGAQpm
ABR9CWFie99Jz9DTMEnzfvJL7c/Owha4NQUFsDlGziuZhFW1I8f/GmTzfZq3cWAMITADASACoUCY
adAswAAAAACMAN5IIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0vA//FcQBFicAEMM402UWgYSgENqPkA+D4AFi5L3e9YySQzFcj7M5OTY61QLygA3oghOhkP
DnnAlyLC+lFgDAGgAMIisAQADaAFgzhgDToFmAAAAAARgBvJRClpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeP/xXEARgnABDDONNlEoQEIDDagAc/cSJ6fh
3KHWS8S5Qn+fjvxHPTqHq7Y8lAnn4RLm1Al+GD32Q+QGfsyrNABEqBp0CzAAAAAAIwA3l4hS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLw
//FcQBFicAEKM4U2UWAYQgIQgEQgENsH5Afc+AWGUY9v8iZEEfBHgch5J56SJC3oWAAZ0SRNCI8J
80k8dg9fgAMwTACJQXAsEVQgGnQLMAAAAAAjADeSiFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8P/xXEARYnABDDONNlN4GEYBCmz+uJ/sFlgJYXSfEvb9
G+9h8kyqT2O8rUzbAAA3TsmBIfXv9oxL395bJSpraAJfywqAGAkWAERUALBYIhp0CzAAAAAAIwA3
kQhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vD/8VxAEYJw
ARAzgIxbKJQKIgSIQCIQCZXv2Aff7oFLtIxHWdqDOuGIYzqc/RlgAAAHl9xPnEuidTqUoATNBQZQ
KADToFmAAAAAARgBvLxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaXB//xXEARYnABCjONFmEoFEoGEIBEIBByP4APv9BAyj5zNIp14hIB
yBHL9wn+WsmgAGZFIpOR413AnmJuLlgC5MoABcUAkFw06BZgAAAAAEYAbyoQpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeD/8VxAEWJwAQwzjTZR
aBRIARCAQnND+CB+p8AgguPLdTnKyET6L53Jcn5vdEGNigADffXQghhfEZKPWpYABhC4AYAWCYAT
ACQFAmGnQLMAAAAAAjADeTCFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0v//FcQBGCcAEMM402USgUQgoQgEQgENh+QD49rsWOP2X7W19MUiQxGHI+d+rk
zx98rwADMjk55CfiTrBHk8js0oAYDCUAzhcNOgWYAAAAABGAG8qEKWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXj/8VxAEWJwAQozjTZQIoQKIgMJ
ACIQCDnMeg/XoFiY/V+Hs7KrieQMS9Q4SzE97LgADNKkZqSPhTwYT49S63LR2CAgXACIAZwNoA3i
O7wABJgAAAAAcfBLkif1PH839dgevS1qAUTv8AAAABvDxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWl4//FcQBFicAEKM402USgUQggSgEG8H6APj7mgXH1v4zaJcUR8Oc0IeN9kSGToAsAA3/tU
UAlE8okC37gAAQIgQADaAFgqEA06BZgAAAAAEYAbyoQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeP/xXEARgnABDDOFNlEoFEQJEYBDYfYA+PYa
Fi2POKTJYnSE/P/i4ietwM6WAGdFk58In4g80keS4P0koAaDMIFQAqFgiGnQLMAAAAAAjADeWCFL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vA
//FcQBFicAEMM4z2cSgUQgoQgEQgEG6P6KsH7/QJl/c2NUxCpSScIjpkNHxqomKgAAAo0Cojx/G4
Hm6TLAGY0GUCoQDToFmAAAAAARgBvLBClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXB//xXEARYnABCjORNlFYKEYBBzj3AHT7hcCJ3s0wOvdt
2z3KXCMn+mq5xU5NAAZ10EkyYS5X7XIaLMduFAC5dcAJmIALBILhp0CzAAAAAAIwA3lQhS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS//8VxAEYJw
AQwzjTZTeBhCARCAQm9879VVf7hDgBLFjV+y+k6ur708TLbJaDjdQMVgAADG/byf0k/SmR9l+LyM
aOqgE/RBQAKky4AoJAUCYadAswAAAAACMAN5EIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tL//xXEATImQBLDOt1KUIkBIhWUqq2C+NUQLXpa5CkIXFmENOv/uf
5PW7m4w/AffObHL2/+D/j633JkwJCNMI8H2BMrtnq6NjW258BdjiG9ATyAJXBSnonWMoWPeLxcfL
rm0bRti2z9X2uxuXjEYiMJZz8+rKYTk4oOZycerPMNGig4dv7JKB84NAfFtgYQBp0CzAAAAAAIwA
4A==
""")
H3_M4A = _b64aa.b64decode("""AAAAHGZ0eXBNNEEgAAAAAE00QSBtcDQyaXNvbQAAAxZtb292AAAAXG12aGQAAAAAAAAAAAAAAAAA
AAPoAAAMJwABAAABAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAIAAAKydHJhawAAAEx0a2hkAAAABwAAAAAAAAAAAAAAAQAAAAAAAAwnAAAA
AAAAAAAAAAAAAQAAAAABAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAAAJebWRpYQAAACBtZGhk
AAAAAAAAAAAAAAAAAACsRAACGABVxAAAAAAALWhkbHIAAAAAAAAAAHNvdW4AAAAAAAAAAAAAAABT
b3VuZEhhbmRsZXIAAAACCW1pbmYAAAAQc21oZAAAAAAAAAAAAAAAJGRpbmYAAAAcZHJlZgAAAAAA
AAABAAAADHVybCAAAAABAAABzXN0YmwAAABdc3RzZAAAAAAAAAABAAAATW1wNGEAAAAAAAAAAQAA
AAAAAAAAAAIAEAAAAACsRAAAAAAAKWVzZHMAAAAAAxsAAQAEE0AVAAAAAAAAAAAAAAAFBCuSCAAG
AQIAAAAYc3R0cwAAAAAAAAABAAAAQwAACAAAAAAcc3RzYwAAAAAAAAABAAAAAQAAAEMAAAABAAAB
IHN0c3oAAAAAAAAAAAAAAEMAAAC5AAAAvwAAALkAAAC3AAAAuQAAALoAAAC6AAAAugAAALkAAAC6
AAAAugAAALoAAAC5AAAAugAAALoAAAC6AAAAuQAAALoAAAC6AAAAugAAALkAAAC6AAAAugAAALoA
AAC5AAAAugAAALoAAAC6AAAAugAAALkAAAC6AAAAugAAALoAAAC5AAAAugAAALoAAAC6AAAAuQAA
ALoAAAC6AAAAugAAALkAAAC6AAAAugAAALoAAAC5AAAAugAAALoAAAC6AAAAuQAAALoAAAC6AAAA
ugAAALoAAAC5AAAAugAAALoAAAC6AAAAuQAAALoAAAC6AAAAugAAALkAAAC6AAAAugAAANcAAACc
AAAAFHN0Y28AAAAAAAAAAQAAAzoAADCmbWRhdCEhRQAUUAFG7d4AIQAAAAAADgwAAYAN8kIUtLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8IUvMgA////8EeHl2KRuQ
0YG6GC/wU38/x+/3XY/Y8kVktdCUDWwL10CJNaAhNrCcCUToRaicQiuuwf3zmjUA/2G+AvIDUGoG
YMgZA111zi+Rkn1DSP5Zv1nDlMdnHk0ViMfdk/t54sUVNSFrX4fKH7Xsq3J4b3ojeU8/bznwGPNa
mmlV8mBsMHcGBsMHc2bbO3yECwR7VDmReb9oUm+CsAPA8DwPEVktdCUDWwL10CJNaAmrSFwAAAAA
AAAAAwchec////wACJucFEIOLzNlGB7acgWuoYtHwDw85s/dxfciQAY+B3lmpPcufe4fuP538jza
4PEiQTkmxCUumSu4glgscS0GoJdC3JP5G+2SPb+WkdXnyOMvEacsjDaROL0m/TdpLY2jsWiy0bcv
GvZPZP5HZsNUqe0lsbY22nFBo1NTU1LJlNNVU5oo60WWWWQ1MwPoWuoYtHwDw9vDdK8kkR0gAAAb
JQAAAAgf9jAAAAAAAMDYAbAAOCEZz/jwCABIYQgqxBcQgJ8vwIpfOCPJYpD7B+WSXeMFKgG0uAkY
gfQN4Jplj9wAAAAAMDAAAAADYAbAABvahClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeCEZyPDwCAAJEF2INAX1dK/AiXzFm1h0Pk54
LxA+gbwLSEAAAAAAA/4YAAMbADYAA3vIhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vIRnIuPAIIEjQXYgg
IQSfQWMghIdUrkfxCe+yfj7Q0SV9nBJiB9A3aQuAAAAAAAAADYAbAABvdBClpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paXgIRnIAPAAAEkwXYg0BH00TzMgl7l84kODYbWxwvED6Bu0hUAAAAAAAwAANgBsADe9iFLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLwIRnIAPAIIEjwXYguIQEfuHJWqiG/ypH5bfRsnz/jH4FXEApBiB9A
3aQuAAAAAAAAADYAbAABvcxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpcHIRnIAtgAAAmgXYg0A2viZ0Et91whDlMR
QZAfQN2kKgAAAAAAjAAA2AGwAb30QpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlwchGcgC2AAACZBd
iDSgZpXOjSOT8HEyTW6AZAfQN2kLgAAAAAAAAA2AGwAAb34QpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpeAhGcgC2AAACZBdiDSgb76UXEB+E5+nTgAyA+gbwTd4AIQAAAAAAD/sYAAMbADYADe9CFLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0vAhGcgC2AAACXBdiDSgy57JIik+A+WSL7UDNDID6Bu0hcAAAAAA
GAABsANgADe+iFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vAhGcgC2AAACYBdiDQDcyEYLiHMvCpK
jVdhYZAfQN2kKgAAAAAAGAABsANgAb3wQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXByEZz/jwCAAI
sF2INAkbK8ol2HhJP8ZX49iPlLuZMxI1WsQPoG7SFwAAAAAAAAAbADYAAN7sIUtLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLwCEZz/jwCABJAF2ILiEBH4CW0AEeD1iHzh95kul5/wRWFAoYgfQN2kKgAAAAAAGAABsA
NgAb3UQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpeCEZz/jwCABIFEAOxAoQgwQgIAAAwMiBiRs2DelE7WBJff3q
xP/LgfvCI/n+8+E9HAl1fKzCLihiB9A3aQuAAAAAACAABsANgABvYBClpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4CEZz/jwCABIoF2INAbEyiIeQyEf
1wc5J+5Ycsv6/NMQPoG7SFQAAAAAADAAA2AGwAN7wIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vIRnIMPAI
KEiQXYgkIQIIQEeYIuSI0n5j0JL9x32DIfBXlmBQs2NsFgEGIH0DdpC4AAAAAAAAANgBsAAG9uEK
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpeIRnIAPAAIEjgXYguIQEfqGC3UEOU44j9mPmqT77wuzQNs4BIxA+gbwHSFQAAAAAA
YwAANgBsAADe4iFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vAIRnIAPAIAEkgXYguIQEfyFOfhE8rbJezvhEQ3+o42ODg
SMQPoG7SFwAAAAAAAAAbADYAAN7qIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vAIRnIAtgAAAlwXYg0wGcFIQYZ
HmnkcnGoOUsMgPoG8E3eACEAAAAAAA/4YAAMbADYAA3u4hS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwhGcgC
2AAACZBdiDQDdLZPaSxvg8gWo3gDID6Bu0hcAAAAAAAAAGwA2AADe/iFLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS8hGcgC2AAACZBdiDSgZ7+fnE2eE61nTkAyA+gbtIVAAAAAABGAABsANgA3v4hS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vAhGcgC2AAACZBdiDQDdKERsIanwSSbTcgBkB9A3aQu
AAAAAAAAADYAbAABvfhClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlwchGcgC2AAACYBdiDSgZmcl
BaT5t4SIzJzvKDID6Bu0hUAAAAAAAwAANgBsADe+CFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8CEZ
z/jwCAAIwF2INAiOCRCPSNsQ/CJ+Egl4t6kQGF/JcQPoG7SFwAAAAAAYAAGwA2AAN7uIUtLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS8CEZz/jwCABJIF2ILiEBH7hF3+S1Mgn8PfOpHj2H2+qjASMQPoG7SFQAAAAA
ADAAA2AGwAN7sIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLyEZz/jwCABJQF2ILiEBH+QLPBHLhIe2eOEuBOvR
eUBIxA+gbtIXAAAAAAAAABsANgAA3u4hS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwCEZyfjwCABIgF2INAf9
jIJ+ooZL+HR5DIfHS9K0n9C/4gfQN2kKgAAAAAAjAAA2AGwAb3cQpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
4CEZyCDwCCAIoF2INAghEKyHjbMkf1NfT0n7R49drr3VMQPoG7SFwAAAAAAAAAbADYAAN7sIUtLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLwIRnIAPAAAEjgXYg0Bjt5BPk+QJfY75zkO98Os4DYP4gfQN4Ju8AEIAAA
AAAB/2MAAGNgBsABvcxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpcHIRnIAPAIAEjAXYguIQEfAji6ZBDmvAiP3d/F
wT8IdnIiG/0gFDED6Bu0hcAAAAAAAAAGwA2AADe5CFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwIRnIAtgAAAmAXYg0
5BulibHkuM+IiCYLEAZAfQN4DpCoAAAAAAMYAAGwA2AABvfBClpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpeIRnIAtgAAAmQXYg0wGaVyo0jh/CGd5CiAZAfQN2kLgAAAAAAAAA2AGwAAb30QpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlwchGcgC2AAACYBdiDQDfzK1hEJPjnBrkIMDID6Bu0hUAAAAAAAwAANg
BsADe/iFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8hGcgC2AAACYBdiDTsGbXJHgE974sIicjA
MgPoG7SFwAAAAAAQAANgBsAAN78IUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vAhGcgC2AAACWBd
iDQGfBCMyMQ7l5fJYPBzYMGQH0DdpCoAAAAAABgAAbADYAG98EKWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlwchGc/48AgACOBdiDQHNb6yXHcyT+q30+I9r4//bcJ7ED6Bu0hcAAAAAAAAAGwA2AADe8CF
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLyEZz/jwCABIsF2INAdudGkfA+gIfma+wBL0XyvAE0kq4gfQN4Dp
CoAAAAAAMYAAGwA2AABvdRClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4CEZz/jwCABIkF2ILiEBHkQ4mUhLzZgC
f7vvisR+EWyrOHqVtAUMQPoG7SFwAAAAAAAAAbADYAAN7kIUtLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vCEZzPDwCABI
oF2INAbFSiIeQoJH9bnjQn7ktyq/r80xA+gbwTd4AIQAAAAAAD/hgAAxsANgADe5iFLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS8CEZyADwCCAIsF2INAd+dkk/B+SJfnE+fJD0txKzlVYr4gfQN2kLgAAAAAAAAA2AGwAA
b3YQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaXgIRnIAPAAAEkwXYg0BB06Qy0sj7W9Gk+A4zNJ8TED6Bu0hUAA
AAAAEYAAGwA2ADe9iFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwIRnIAPAIIEkwXYggIQMIQEf4sI5O
ATxFUl6H92kNZntJHBxIBIxA+gbtIXAAAAAAAAABsANgAA3uQhS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS8IRnIAtgA
AAmAXYg0oGbVILeR4p4kJxKLlLDID6Bu0hUAAAAAAAwAANgBsADe+iFLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0vAIRnIAtgAAAlwXYg0wM/As7xiWU8wkBVG8AZAfQN2kLgAAAAAAwAANgBsAAb30Qpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4hGcgC2AAACXBdiDSgy8DuqMTseZMm3IWaGQH0DdpCoAAA
AAABgAAbADYAG9+EKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlp
aWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXghGcgC2AAACaBdiDQDa8IiSQ0v
ZiTJjkAMgPoG7SFwAAAAAAAAAbADYAAN7+IUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwhGcgC
2AAACYBdiDSgZmclDaT5/4MIzprvKDID6Bu0hUAAAAAAAwAANgBsADe+iFLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0vAhGc/48AgACTBdiDQEPdhHJziHsT1SS3mR0YeFxA+gbtIXAAAAAABAAA2AGwAA
3vQhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLwCEZz/jwCABIkF2INAjImOKS8sbkn+1L8MRH4CdXJwRZ
tcWIH0DeCbvABCAAAAAAAf9jAABjYAbAAb3AQpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXByEZz/jwCABJIF2ILiEBH8gW
mCOxEQ+NPKSXKoG0HkoCRiB9A3aQuAAAAAAAAADYAbAABvdxClpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaXiEZ
yvDwCABJAF2ILiEBH6g/l4nxMRL6ScnIddgdXTReBIxA+gbwHSFQAAAAAAYwAANgBsAADe6CFLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0vCEZyADwACBIoF2ILiEBHwIIRC4h4y0JH9Q32JJ+zOW4C691QBFiB9A3aQuA
AAAAAAAADYAbAABvchClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4CEZyADwAABJAF2INAY62IT32AJfK74sEOe7P5pU
HxA+gbtIVAAAAAAAMAADYAbAA3vIhS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0vIRnIAPAIAEkAXYguIQEf
uFCoUENRjyPw2+cRPjnDfrquIBQxA+gbtIXAAAAAAAAABsANgAA3ughS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLw
IRnIAtgAAAlwXYg0A3gxN0QlyPyeQm4CJCBkB9A3aQqAAAAAACMAADYAbABvfRClpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl
paWlpaWlpaWlpaWlpaXgIRnIAtgAAAmQXYg0oGaVwRpG34RyfOboBkB9A3aQuAAAAAAAAADYAbAA
BvfxClpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpeIRnIAtgAAAlwXYg0Bn4BkGMQwPmMkLCSQYGQ
H0DdpCoAAAAAABgAAbADYAG98EKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlwchGcgC2AAACYBdiDSg
ZtckmAT4R4oIwaTnAMgPoG7SFwAAAAAAYAAGwA2AAN76IUtLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tL
S8AhGcgC2AAACYBdiDQDcyEYjCHQ/BJKtTdhYZAfQN4Ju8AEIAAAAAAB/wwAAY2AGwABveBClpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaW
lpaWlpaWlpaWlpaWlpaWlwchGc/48AgACPBdiDQGK0zkuG4sn9Avl6R6pwb722T2IH0DdpC4AAAA
AAAAANgBsAAG95EKWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpa
WlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWl4hGc/48AgASPBdiC4hAR+AltwBHj9Uh9Yf
eBLt2f+mNo6AixA+gbtIVAAAAAAAMAADYAbAA3ughS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0t
LS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLyEZz/jwCABIgF2I
LiEBHAhxNAiXqC4T/hufCsj8cdVWcjoF9AUMQPoG7SFwAAAAAAQAANgBsAAN7kIUtLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0
tLS0vCEZzPjwCABIoF2ILiEBHkODAREPIM0j+tb1AT9xZCgX5LbAFDED6Bu0hUAAAAAAAwAANgBs
ADe5iFLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS0tLS
0tLS0tLS0tLS0tLS0tLS0tLS8CEZ1I3lDCICiEzQM/PR8VwjSNgG1rlKQhFjwHpEF+D/B/f/389Y
IAgMpApLMDbOVxkzpJqRj8ufsmEIJZmCYPzSZVk8LFJeD+QkM5Uuw2Z/wf3/m99xAgIhAg7MBkjR
f3P8nzXkvpD/h/+faI8yn9z/j/Fx/lD1j8hzQ+N//0//P7XSeUPuH3zvCNMP+5/f+843sDzj6hzQ
/JH5jpIoUsQQAjD2xABaHtiAC0PbEAFoeuAAcPXAAOHxpuZ1IJBEAZAfQtcpSEIt2kLgAAAAAAAA
A2AGwAAcIRnUnbSWohGCVC0KK3yLeQ0i0nw1dgzB4gAAPigQZUJw3OoiLWkVnokNbAJHYSc8k1NZ
D+dImWRc8i5VikqIRNDqDQawpWlpyjzS0K7wtGge5P5oPfRk+B7wnzG94X/ge8J/2RLecCoASgxp
QHhgzAABiB9DV2DMHiAAA+KBBlQm8G0pFNDQAAAAAAdUpvEBgAAAAAMADIIUtLS8
""")


# AAC-S2: <audio> HE-AAC. h1.aac = 880 Hz 3.0 s
# 44.1 kHz stereo HE-AAC v1 ADTS 32 kbit/s (implicit
# SBR); h2.aac = 440 Hz L / 660 Hz R HE-AAC v2
# (PS) ADTS 24 kbit/s; h3.m4a = 550 Hz stereo
# HE-AAC v1 MP4 explicit ASC; bad.aac = AAC Main,
# refused. Upstream fdk-aac 2.0.3 encodes, base64
# below (state/aac-s2/gen-guest-fixtures.py).
AAC2 = """<!DOCTYPE html>
<html><head><title>Aac2 Page</title></head>
<body>
<h1>HE-AAC Element</h1>
<audio id="ha" src="h1.aac" controls></audio>
<audio id="hb" src="h2.aac" controls></audio>
<audio id="hc" controls><source src="h3.m4a"></audio>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var ha = document.getElementById("ha");
var hb = document.getElementById("hb");
var hc = document.getElementById("hc");
var bad = document.getElementById("bad");
var lm = 0, tu = 0, ct1 = -1;
function f2(x) { return Math.round(x * 100) / 100; }
function cp(m) {
  var r = ha.canPlayType(m);
  return r === "" ? "-" : r;
}
console.log("AAC2 cpt " +
  cp('audio/mp4; codecs="mp4a.40.2"') + "," +
  cp('audio/mp4; codecs="mp4a.40.5"') + "," +
  cp('audio/mp4; codecs="mp4a.40.29"') + "," +
  cp('audio/mp4; codecs="mp4a.40.1"') + "," +
  cp("audio/aac"));
console.log("AAC2 init haDur=" + f2(ha.duration) +
  " hbDur=" + f2(hb.duration) +
  " hcDur=" + f2(hc.duration) +
  " ready=" + ha.readyState + "/" + hb.readyState +
  "/" + hc.readyState +
  " paused=" + ha.paused +
  " badReady=" + bad.readyState);
ha.addEventListener("loadedmetadata", function() {
  lm++; console.log("AAC2 lm ha dur=" + f2(ha.duration));
});
hb.addEventListener("loadedmetadata", function() {
  lm++; console.log("AAC2 lm hb dur=" + f2(hb.duration));
});
hc.addEventListener("loadedmetadata", function() {
  lm++; console.log("AAC2 lm hc dur=" + f2(hc.duration));
});
bad.addEventListener("error", function() {
  console.log("AAC2 bad error ready=" + bad.readyState);
});
ha.addEventListener("timeupdate", function() { tu++; });
ha.addEventListener("play", function() {
  console.log("AAC2 ev play paused=" + ha.paused);
});
ha.addEventListener("ended", function() {
  console.log("AAC2 ev ended ct=" + f2(ha.currentTime) +
    " paused=" + ha.paused + " ended=" + ha.ended +
    " tu=" + tu);
  hb.play().then(function() {
    console.log("AAC2 hb playing paused=" + hb.paused);
  }, function(e) {
    console.log("AAC2 hb playerr " + e.name);
  });
  setTimeout(function() {
    console.log("AAC2 hb ct=" + f2(hb.currentTime));
    hb.pause();
    hc.play().then(function() {
      console.log("AAC2 hc playing paused=" + hc.paused);
    }, function(e) {
      console.log("AAC2 hc playerr " + e.name);
    });
    setTimeout(function() {
      console.log("AAC2 hc ct=" + f2(hc.currentTime));
      hc.pause();
      console.log("AAC2 DONE lm=" + lm);
    }, 900);
  }, 900);
});
setTimeout(function() {
  console.log("AAC2 start lm=" + lm);
  ha.play().then(function() {
    console.log("AAC2 ha playing paused=" + ha.paused);
  }, function(e) {
    console.log("AAC2 playerr " + e.name);
  });
  setTimeout(function() {
    ct1 = ha.currentTime;
    console.log("AAC2 ha ct1=" + f2(ct1));
    ha.pause();
    setTimeout(function() {
      console.log("AAC2 ha frozen ct=" +
        f2(ha.currentTime) + " d=" +
        f2(ha.currentTime - ct1));
      ha.currentTime = 2.4;
      console.log("AAC2 ha seek ct=" +
        f2(ha.currentTime));
      ha.play();
    }, 700);
  }, 1200);
}, 600);
</script>
</body></html>
"""

# MEDIA-S2: MPEG-2/2.5 MP3 + playbackRate +
# buffered/seekable + canPlayType. lsf2.mp3 = MPEG-2
# 22050 Hz stereo 64 kbps (880/440 Hz, 3.0 s);
# lsf25.mp3 = MPEG-2.5 11025 Hz mono 24 kbps
# (660 Hz, 3.0 s); v = demo.webm (VIDEO-S1);
# bad.aac = AAC Main, refused (empty ranges leg).
MEDIA2 = """<!DOCTYPE html>
<html><head><title>Media2 Page</title></head>
<body>
<h1>Media Polish</h1>
<audio id="a1" src="lsf2.mp3" controls></audio>
<audio id="a2" src="lsf25.mp3" controls></audio>
<video id="v" src="demo.webm" controls></video>
<audio id="bad" src="bad.aac" controls></audio>
<script>
var a1 = document.getElementById("a1");
var a2 = document.getElementById("a2");
var v = document.getElementById("v");
var bad = document.getElementById("bad");
var rc = 0;
function f2(x) { return Math.round(x * 100) / 100; }
function cp(el, m) {
  var r = el.canPlayType(m);
  return r === "" ? "-" : r;
}
console.log("M2 cptA " +
  cp(a1, "audio/mpeg") + "," +
  cp(a1, 'audio/mpeg; codecs="mp3"') + "," +
  cp(a1, "audio/wav") + "," +
  cp(a1, 'audio/wav; codecs="1"') + "," +
  cp(a1, "audio/ogg") + "," +
  cp(a1, 'audio/ogg; codecs="opus"') + "," +
  cp(a1, 'audio/ogg; codecs="vorbis"') + "," +
  cp(a1, 'audio/ogg; codecs="flac"') + "," +
  cp(a1, 'audio/ogg; codecs="theora"') + "," +
  cp(a1, "audio/opus") + "," +
  cp(a1, "audio/flac") + "," +
  cp(a1, "audio/aac") + "," +
  cp(a1, 'audio/mp4; codecs="mp4a.40.2"') + "," +
  cp(a1, 'audio/mp4; codecs="mp4a.40.5"') + "," +
  cp(a1, 'audio/mp4; codecs="mp4a.40.1"') + "," +
  cp(a1, "audio/webm") + "," +
  cp(a1, "video/webm") + "," +
  cp(a1, "") + "," +
  cp(a1, "garbage") + "," +
  cp(a1, 'audio/mpeg; codecs="opus"'));
console.log("M2 cptV " +
  cp(v, "video/webm") + "," +
  cp(v, 'video/webm; codecs="vp8"') + "," +
  cp(v, 'video/webm; codecs="vp8, opus"') + "," +
  cp(v, 'video/webm; codecs="vp8, vorbis"') + "," +
  cp(v, 'video/webm; codecs="vp9"') + "," +
  cp(v, 'video/webm; codecs="opus"') + "," +
  cp(v, "video/mp4") + "," +
  cp(v, 'video/mp4; codecs="avc1.640028, mp4a.40.2"') +
  "," + cp(v, "video/ogg") + "," +
  cp(v, "audio/mpeg"));
console.log("M2 init a1Dur=" + f2(a1.duration) +
  " a2Dur=" + f2(a2.duration) +
  " vDur=" + f2(v.duration) +
  " ready=" + a1.readyState + "/" + a2.readyState +
  "/" + v.readyState + " badReady=" + bad.readyState +
  " rate=" + a1.playbackRate +
  " drate=" + a1.defaultPlaybackRate);
console.log("M2 ranges a1buf=" + a1.buffered.length +
  "," + f2(a1.buffered.start(0)) + "," +
  f2(a1.buffered.end(0)) +
  " a1seek=" + a1.seekable.length + "," +
  f2(a1.seekable.end(0)) +
  " vbuf=" + v.buffered.length + "," +
  f2(v.buffered.end(0)) +
  " badbuf=" + bad.buffered.length +
  " badseek=" + bad.seekable.length);
try {
  a1.buffered.start(1);
  console.log("M2 rangeErr none");
} catch (e) {
  console.log("M2 rangeErr " + e.name);
}
a2.addEventListener("ratechange", function() { rc++; });
a2.addEventListener("ended", function() {
  console.log("M2 a2 ended ct=" + f2(a2.currentTime) +
    " paused=" + a2.paused + " rc=" + rc);
  v.playbackRate = 2;
  v.play().then(function() {
    console.log("M2 v playing rate=" + v.playbackRate);
  }, function(e) {
    console.log("M2 v playerr " + e.name);
  });
  setTimeout(function() {
    console.log("M2 v ct=" + f2(v.currentTime));
    v.pause();
    console.log("M2 DONE rc=" + rc);
  }, 900);
});
setTimeout(function() {
  a1.play();
  setTimeout(function() {
    console.log("M2 a1 ct1=" + f2(a1.currentTime));
    a1.pause();
    a2.playbackRate = 0.5;
    console.log("M2 a2 rate=" + a2.playbackRate);
    a2.play();
    setTimeout(function() {
      console.log("M2 a2 half ct=" + f2(a2.currentTime));
      a2.pause();
      a2.currentTime = 0;
      a2.playbackRate = 2;
      a2.play();
    }, 1600);
  }, 1100);
}, 600);
/* clamp + reject legs, after the transport script
   is running (rate writes on paused a1) */
setTimeout(function() {
  a1.playbackRate = 10;
  console.log("M2 clampHi=" + a1.playbackRate);
  a1.playbackRate = 0.1;
  console.log("M2 clampLo=" + a1.playbackRate);
  try {
    a1.playbackRate = 0;
    console.log("M2 rate0 none");
  } catch (e) {
    console.log("M2 rate0 " + e.name);
  }
  try {
    a1.playbackRate = -2;
    console.log("M2 rateNeg none");
  } catch (e) {
    console.log("M2 rateNeg " + e.name);
  }
  a1.defaultPlaybackRate = 1.5;
  console.log("M2 drateSet=" + a1.defaultPlaybackRate +
    " rateStill=" + a1.playbackRate);
  a1.playbackRate = 1;
}, 300);
</script>
</body></html>
"""
LSF2_MP3 = _b64.b64decode("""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
qqqqqqqqqqqqqqqqqqqqqqqqqqqqqg==""")
LSF25_MP3 = _b64.b64decode("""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
SMCATGhWOi4lM6D2MQBzMUgxMBhQMbinhqIrBLSLKhAJqroLzxjoHJKGRgcCYjBAmBqFxyVX6VCt
kDJFNJDFwCBg8P/jMMT0IPDCFAFQ+AAMDADhsuCpRjz98ypXbn3HjkUfxHlpC1mBLWXzD2u7/9/O
Zzkrtw/WsVGUu4ymKOVHmvPjDX6////+k+cr25flhlSclkdkz6yF9sH+lcNTctlPNf//+///3bp+
87hyk3nnn9uKx6zKqeVW4zVjNBS1r8q//////////w5Y538+29YYc/mfbeuWpTnKakpqWv/jMsT/
QnvGXAOZ6AKtTTOVWxKbFNqmujcoVSYCbUMBCjCgImARRtVXgUBASDAQqgLf/w2AgIwoCJgZVLjH
VoUSQYCahQICY1AVgEQYUYUBXYKAiSDATUBNV4x9ZmNVWMX//qAiSDATUKe1DgaAoKiINaxoKlga
Kh3vBoqGix3ySj34dWdV8NKDq/g0sNKqTEFNRTMuMTAwqqqqqqr/4zLEhR2SHVwLwxgAqqqqqqqq
qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqq
qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqq
qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqq""")

WEBGL = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>WebGL Page</title>
</head>
<body>
<h1>WebGL S1</h1>
<p id="out">webgl fixture</p>
<canvas id="cv" width="480" height="480">FALLBACKXYZ</canvas>
<p>webgl end</p>
<script>
function ck(name, cond) {
  console.log("GL " + name + "=" + (cond ? "ok" : "FAIL"));
}
var cv = document.getElementById("cv");
var gl = cv.getContext("webgl");
ck("ctx", !!gl && gl instanceof WebGLRenderingContext);
ck("canvas-backref", gl.canvas === cv);
ck("drawing-buffer", gl.drawingBufferWidth === 480 &&
   gl.drawingBufferHeight === 480);
ck("version", /WebGL 1.0/.test(gl.getParameter(gl.VERSION)));
ck("max-texture", gl.getParameter(gl.MAX_TEXTURE_SIZE) >= 1024);
ck("ext-null", gl.getExtension("OES_texture_float") === null);
ck("attrs", gl.getContextAttributes().antialias === false);

function compile(type, src) {
  var s = gl.createShader(type);
  gl.shaderSource(s, src);
  gl.compileShader(s);
  if (!gl.getShaderParameter(s, gl.COMPILE_STATUS))
    console.log("GL shaderlog " + gl.getShaderInfoLog(s));
  return s;
}
function program(vs, fs) {
  var p = gl.createProgram();
  gl.attachShader(p, compile(gl.VERTEX_SHADER, vs));
  gl.attachShader(p, compile(gl.FRAGMENT_SHADER, fs));
  gl.linkProgram(p);
  if (!gl.getProgramParameter(p, gl.LINK_STATUS))
    console.log("GL proglog " + gl.getProgramInfoLog(p));
  return p;
}
var VS_COLOR =
  "attribute vec3 aPos; attribute vec3 aCol;" +
  "uniform mat4 uMVP; varying vec3 vCol;" +
  "void main(){ vCol = aCol;" +
  " gl_Position = uMVP * vec4(aPos, 1.0); }";
var FS_COLOR =
  "precision mediump float; varying vec3 vCol;" +
  "void main(){ gl_FragColor = vec4(vCol, 1.0); }";
var VS_TEX =
  "attribute vec2 aPos; attribute vec2 aUV;" +
  "varying vec2 vUV;" +
  "void main(){ vUV = aUV;" +
  " gl_Position = vec4(aPos, 0.0, 1.0); }";
var FS_TEX =
  "precision mediump float; varying vec2 vUV;" +
  "uniform sampler2D uTex;" +
  "void main(){ gl_FragColor = texture2D(uTex, vUV); }";
var VS_FLAT =
  "attribute vec2 aPos; uniform vec4 uCol;" +
  "varying vec4 vCol;" +
  "void main(){ vCol = uCol;" +
  " gl_Position = vec4(aPos, 0.0, 1.0); }";
var FS_FLAT =
  "precision mediump float; varying vec4 vCol;" +
  "void main(){ gl_FragColor = vCol; }";

/* compile-error leg: unsupported construct must fail
   with a log, never silently draw */
var bad = compile(gl.FRAGMENT_SHADER,
  "precision mediump float;" +
  "struct Light { vec3 p; };" +
  "void main(){ gl_FragColor = vec4(1.0); }");
ck("compile-error", !gl.getShaderParameter(bad,
   gl.COMPILE_STATUS) &&
   gl.getShaderInfoLog(bad).length > 0);
var bad2 = compile(gl.VERTEX_SHADER,
  "attribute vec3 aPos;" +
  "void main(){ gl_Position = vec4(aMissing, 1.0); }");
ck("undeclared-error", !gl.getShaderParameter(bad2,
   gl.COMPILE_STATUS));

var progColor = program(VS_COLOR, FS_COLOR);
ck("link-color", gl.getProgramParameter(progColor,
   gl.LINK_STATUS));
ck("active-attribs", gl.getProgramParameter(progColor,
   gl.ACTIVE_ATTRIBUTES) === 2);
var aPos = gl.getAttribLocation(progColor, "aPos");
var aCol = gl.getAttribLocation(progColor, "aCol");
var uMVP = gl.getUniformLocation(progColor, "uMVP");
ck("locations", aPos >= 0 && aCol >= 0 && aPos !== aCol &&
   !!uMVP);
ck("missing-attrib", gl.getAttribLocation(progColor,
   "nope") === -1);
ck("missing-uniform", gl.getUniformLocation(progColor,
   "nope") === null);

function buffer(data, target) {
  var b = gl.createBuffer();
  gl.bindBuffer(target || gl.ARRAY_BUFFER, b);
  gl.bufferData(target || gl.ARRAY_BUFFER, data,
                gl.STATIC_DRAW);
  return b;
}
function matIdentity() {
  return new Float32Array([1,0,0,0, 0,1,0,0, 0,0,1,0,
                           0,0,0,1]);
}
function matMul(a, b) {
  var o = new Float32Array(16);
  for (var c = 0; c < 4; c++)
    for (var r = 0; r < 4; r++) {
      var s = 0;
      for (var k = 0; k < 4; k++)
        s += a[k*4+r] * b[c*4+k];
      o[c*4+r] = s;
    }
  return o;
}
function matPerspective(fovy, aspect, near, far) {
  var f = 1 / Math.tan(fovy / 2);
  var o = new Float32Array(16);
  o[0] = f / aspect; o[5] = f;
  o[10] = (far + near) / (near - far);
  o[11] = -1;
  o[14] = 2 * far * near / (near - far);
  return o;
}
function matTranslate(x, y, z) {
  var o = matIdentity();
  o[12] = x; o[13] = y; o[14] = z;
  return o;
}
function matRotY(a) {
  var o = matIdentity(), c = Math.cos(a), s = Math.sin(a);
  o[0] = c; o[8] = s; o[2] = -s; o[10] = c;
  return o;
}
function matRotX(a) {
  var o = matIdentity(), c = Math.cos(a), s = Math.sin(a);
  o[5] = c; o[9] = -s; o[6] = s; o[10] = c;
  return o;
}

/* cube geometry: 24 verts, per-face colors */
var FACES = [
  /* +z red */    [0,0,1,  1,0,0],
  /* -z cyan */   [0,0,-1, 0,1,1],
  /* +x green */  [1,0,0,  0,1,0],
  /* -x magenta-ish purple */ [-1,0,0, 0.5,0,0.5],
  /* +y blue */   [0,1,0,  0,0,1],
  /* -y yellow */ [0,-1,0, 1,1,0]
];
var cubePos = [], cubeCol = [], cubeIdx = [];
for (var fi = 0; fi < 6; fi++) {
  var n = FACES[fi], col = [n[3], n[4], n[5]];
  var axis = n[0] !== 0 ? 0 : n[1] !== 0 ? 1 : 2;
  var sign = n[axis];
  var u = (axis + 1) % 3, v = (axis + 2) % 3;
  var corners = [[-1,-1],[1,-1],[1,1],[-1,1]];
  for (var ci = 0; ci < 4; ci++) {
    var p = [0,0,0];
    p[axis] = sign;
    p[u] = corners[ci][0] * sign;
    p[v] = corners[ci][1];
    cubePos.push(p[0]*0.7, p[1]*0.7, p[2]*0.7);
    cubeCol.push(col[0], col[1], col[2]);
  }
  var base = fi * 4;
  cubeIdx.push(base, base+1, base+2, base, base+2, base+3);
}
var cubePosBuf = buffer(new Float32Array(cubePos));
var cubeColBuf = buffer(new Float32Array(cubeCol));
var cubeIdxBuf = buffer(new Uint16Array(cubeIdx),
                        gl.ELEMENT_ARRAY_BUFFER);

function drawCube(angle) {
  gl.useProgram(progColor);
  gl.bindBuffer(gl.ARRAY_BUFFER, cubePosBuf);
  gl.enableVertexAttribArray(aPos);
  gl.vertexAttribPointer(aPos, 3, gl.FLOAT, false, 0, 0);
  gl.bindBuffer(gl.ARRAY_BUFFER, cubeColBuf);
  gl.enableVertexAttribArray(aCol);
  gl.vertexAttribPointer(aCol, 3, gl.FLOAT, false, 0, 0);
  gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, cubeIdxBuf);
  var mvp = matMul(matPerspective(0.9, 1, 0.1, 10),
            matMul(matTranslate(0, 0, -3.2),
            matMul(matRotY(angle), matRotX(angle * 0.6))));
  gl.uniformMatrix4fv(uMVP, false, mvp);
  gl.drawElements(gl.TRIANGLES, 36, gl.UNSIGNED_SHORT, 0);
}

/* perf leg: 20 cube frames at 480x480, depth on */
gl.viewport(0, 0, 480, 480);
gl.enable(gl.DEPTH_TEST);
var t0 = Date.now();
for (var fr = 0; fr < 20; fr++) {
  gl.clearColor(0, 0, 0.25, 1);
  gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
  drawCube(fr * 0.15);
}
var perfMs = Date.now() - t0;
console.log("GL PERF cube20 ms=" + perfMs);
ck("perf-ran", perfMs >= 0);

/* ---- final picture ---- */
gl.disable(gl.BLEND);
gl.viewport(0, 0, 480, 480);
gl.clearColor(0, 0, 0.5, 1);
gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);

var progFlat = program(VS_FLAT, FS_FLAT);
var fPos = gl.getAttribLocation(progFlat, "aPos");
var fCol = gl.getUniformLocation(progFlat, "uCol");
function flatQuad(x0, y0, x1, y1, r, g, b, a) {
  gl.useProgram(progFlat);
  buffer(new Float32Array([x0,y0, x1,y0, x1,y1,
                           x0,y0, x1,y1, x0,y1]));
  gl.enableVertexAttribArray(fPos);
  gl.vertexAttribPointer(fPos, 2, gl.FLOAT, false, 0, 0);
  gl.uniform4f(fCol, r, g, b, a);
  gl.drawArrays(gl.TRIANGLES, 0, 6);
}
/* magenta origin block, canvas top-left 24x24 */
flatQuad(-1, 0.9, -0.9, 1, 1, 0, 1, 1);

/* triangle, top-left quadrant (GL viewport y=240) */
gl.viewport(0, 240, 240, 240);
gl.useProgram(progColor);
buffer(new Float32Array([-0.8,-0.8,0, 0.8,-0.8,0,
                         0,0.8,0]));
gl.enableVertexAttribArray(aPos);
gl.vertexAttribPointer(aPos, 3, gl.FLOAT, false, 0, 0);
buffer(new Float32Array([1,0,0, 0,1,0, 0,0,1]));
gl.enableVertexAttribArray(aCol);
gl.vertexAttribPointer(aCol, 3, gl.FLOAT, false, 0, 0);
gl.uniformMatrix4fv(uMVP, false, matIdentity());
gl.drawArrays(gl.TRIANGLES, 0, 3);

/* cube, top-right quadrant, fixed angle */
gl.viewport(240, 240, 240, 240);
gl.enable(gl.DEPTH_TEST);
drawCube(0.6);

/* texture quad, bottom-left quadrant */
gl.viewport(0, 0, 240, 240);
var progTex = program(VS_TEX, FS_TEX);
ck("link-tex", gl.getProgramParameter(progTex,
   gl.LINK_STATUS));
var tPos = gl.getAttribLocation(progTex, "aPos");
var tUV = gl.getAttribLocation(progTex, "aUV");
var tex = gl.createTexture();
gl.activeTexture(gl.TEXTURE0);
gl.bindTexture(gl.TEXTURE_2D, tex);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER,
                 gl.NEAREST);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER,
                 gl.NEAREST);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S,
                 gl.CLAMP_TO_EDGE);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T,
                 gl.CLAMP_TO_EDGE);
/* row0 (bottom): red green; row1: blue white */
gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 2, 2, 0, gl.RGBA,
              gl.UNSIGNED_BYTE,
              new Uint8Array([255,0,0,255, 0,255,0,255,
                              0,0,255,255, 255,255,255,255]));
gl.useProgram(progTex);
buffer(new Float32Array([-0.9,-0.9, 0.9,-0.9, 0.9,0.9,
                         -0.9,-0.9, 0.9,0.9, -0.9,0.9]));
gl.enableVertexAttribArray(tPos);
gl.vertexAttribPointer(tPos, 2, gl.FLOAT, false, 0, 0);
buffer(new Float32Array([0,0, 1,0, 1,1, 0,0, 1,1, 0,1]));
gl.enableVertexAttribArray(tUV);
gl.vertexAttribPointer(tUV, 2, gl.FLOAT, false, 0, 0);
gl.uniform1i(gl.getUniformLocation(progTex, "uTex"), 0);
gl.drawArrays(gl.TRIANGLES, 0, 6);

/* blend, bottom-right quadrant */
gl.viewport(240, 0, 240, 240);
gl.disable(gl.DEPTH_TEST);
flatQuad(-0.9, -0.9, 0.9, 0.9, 1, 0, 0, 1);
gl.enable(gl.BLEND);
gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
flatQuad(-0.9, -0.9, 0.9, 0.9, 0, 1, 0, 0.5);
gl.disable(gl.BLEND);

/* readPixels legs (GL coords, origin bottom-left) */
var px = new Uint8Array(4);
function readAt(x, y) {
  gl.readPixels(x, y, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
  return [px[0], px[1], px[2], px[3]];
}
var org = readAt(12, 467);
ck("readpixels-origin", org[0] > 240 && org[1] < 16 &&
   org[2] > 240);
var texBR = readAt(60, 60);
ck("readpixels-tex-red", texBR[0] > 240 && texBR[1] < 16);
var blendC = readAt(360, 120);
ck("readpixels-blend", Math.abs(blendC[0] - 128) <= 3 &&
   Math.abs(blendC[1] - 128) <= 3 && blendC[2] < 16);
ck("no-error", gl.getError() === gl.NO_ERROR);
ck("is-buffer", gl.isBuffer(cubePosBuf));
ck("is-texture", gl.isTexture(tex));
console.log("GL DONE");
</script>
</body>
</html>
"""


ROUTES = {
    "/": (200, INDEX),
    "/media.html": (200, MEDIA),
    "/video.html": (200, VIDEO),
    "/opus.html": (200, OPUS),
    "/vorbis.html": (200, VORBIS),
    "/vorbis-video.html": (200, VORBIS_VIDEO),
    "/flac.html": (200, FLAC),
    "/aac.html": (200, AAC),
    "/aac2.html": (200, AAC2),
    "/media2.html": (200, MEDIA2),
    "/index.html": (200, INDEX),
    "/page2.html": (200, PAGE2),
    "/style.html": (200, STYLE),
    "/par.html": (200, PAR),
    "/cimgs.html": (200, CIMGS),
    "/form.html": (200, FORM),
    "/form2.html": (200, FORM2),
    "/saveimg.html": (200, SAVEIMG),
    "/webp.html": (200, WEBP),
    "/webp2.html": (200, WEBP2),
    "/gifgal.html": (200, GIFGAL),
    "/js.html": (200, JSMAIN),
    "/jsnav.html": (200, JSNAV),
    "/jsloop.html": (200, JSLOOP),
    "/jsext.html": (200, JSEXT),
    "/jsdom.html": (200, JSDOM),
    "/dom3.html": (200, DOM3),
    "/js4.html": (200, JS4),
    "/style1.html": (200, STYLE1),
    "/jsnet.html": (200, JSNET),
    "/jsmix.html": (200, JSMIX),
    "/jsfetch.html": (200, JSFETCH),
    "/jsfetch2.html": (200, JSFETCH2),
    "/jsxhr.html": (200, JSXHR),
    "/keep1.html": (200, KEEP1),
    "/keep2.html": (200, KEEP2),
    "/keep3.html": (200, KEEP3),
    "/keep4.html": (200, KEEP4),
    "/keepaudio.html": (200, KEEPAUDIO),
    "/tab1.html": (200, TAB1),
    "/tab2.html": (200, TAB2),
    "/tab3.html": (200, TAB3),
    "/ws.html": (200, WS),
    "/wss.html": (200, WSS),
    "/wsdns.html": (200, WSDNS),
    "/wssdns.html": (200, WSSDNS),
    "/mgn1.html": (200, MGN1),
    "/mgn2.html": (200, MGN2),
    "/mgn3.html": (200, MGN3),
    "/mgn4.html": (200, MGN4),
    "/css2a.html": (200, CSS2A),
    "/css2b.html": (200, CSS2B),
    "/css2c.html": (200, CSS2C),
    "/css3a.html": (200, CSS3A),
    "/css3a.css": (200, CSS3A_CSS),
    "/css3b.html": (200, CSS3B),
    "/css3b.css": (200, CSS3B_CSS),
    "/css3b2.css": (200, CSS3B2_CSS),
    "/imp1.html": (200, IMP1),
    "/imp1.css": (200, IMP1_CSS),
    "/imp1b.css": (200, IMP1B_CSS),
    "/imp2.html": (200, IMP2),
    "/imp/imp2a.css": (200, IMP2A_CSS),
    "/imp/imp2b.css": (200, IMP2B_CSS),
    "/imp3.html": (200, IMP3),
    "/imp3a.css": (200, IMP3A_CSS),
    "/imp3b.css": (200, IMP3B_CSS),
    "/imp4.html": (200, IMP4),
    "/imp4b.css": (200, IMP4B_CSS),
    "/imp5.html": (200, IMP5),
    "/imp5p.css": (200, IMP5P_CSS),
    "/imp5s.css": (200, IMP5S_CSS),
    "/css4a.html": (200, CSS4A),
    "/css4b.html": (200, CSS4B),
    "/css4c.html": (200, CSS4C),
    "/css5a.html": (200, CSS5A),
    "/css5b.html": (200, CSS5B),
    "/css5c.html": (200, CSS5C),
    "/css5d.html": (200, CSS5D),
    "/css6a.html": (200, CSS6A),
    "/css6b.html": (200, CSS6B),
    "/css6c.html": (200, CSS6C),
    "/css6d.html": (200, CSS6D),
    "/css7a.html": (200, CSS7A),
    "/css7b.html": (200, CSS7B),
    "/css7c.html": (200, CSS7C),
    "/css7d.html": (200, CSS7D),
    "/css8.html": (200, CSS8),
    "/css8-hit.css": (200, CSS8_HIT_CSS),
    "/css8-skip.css": (200, CSS8_SKIP_CSS),
    "/grid2a.html": (200, GRID2A),
    "/grid2b.html": (200, GRID2B),
    "/grid2c.html": (200, GRID2C),
    "/grid2d.html": (200, GRID2D),
    "/css9a.html": (200, CSS9A),
    "/css9b.html": (200, CSS9B),
    "/css9c.html": (200, CSS9C),
    "/css9d.html": (200, CSS9D),
    "/tbl1.html": (200, TBL1),
    "/tbl2.html": (200, TBL2),
    "/tbl3.html": (200, TBL3),
    "/anim.html": (200, ANIM_HTML),
    "/anim2.html": (200, ANIM2),
    "/storage.html": (200, STORAGE),
    "/idb.html": (200, IDB),
    "/canvas.html": (200, CANVAS),
    "/svg.html": (200, SVG),
    "/canvas2.html": (200, CANVAS2),
    "/canvas3.html": (200, CANVAS3),
    "/webgl.html": (200, WEBGL),
    "/css10.html": (200, CSS10),
    "/disp.html": (200, DISP_HTML),
    "/ext.js": (200, EXT_JS),
}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, *args):
        pass

    def _log(self, status):
        line = (time.strftime("%Y-%m-%dT%H:%M:%S ") +
                f"WEBTEST GET {self.path} -> {status}\n")
        with open(LOGPATH, "a") as fh:
            fh.write(line)

    def _dl2(self, path):
        """DL-S2 download fixtures. Every request is
        logged with its Range header (the wire evidence
        the drive checks resume against)."""
        import re as _re
        bodies = {
            "/dl2big.bin": DL2_BIG,
            "/dl2huge.bin": DL2_HUGE,
            "/dl2cut.bin": DL2_CUT,
            "/dl2norange.bin": DL2_NORANGE,
            "/dl2slow.bin": DL2_SLOW,
            "/dl2name": DL2_NAME_BODY,
        }
        body = bodies[path]
        rng = self.headers.get("Range") or "-"
        start = end = None
        m = _re.match(r"bytes=(\d+)-(\d*)$", rng)
        if m and path != "/dl2norange.bin":
            start = int(m.group(1))
            end = int(m.group(2)) if m.group(2) \
                else len(body) - 1
            end = min(end, len(body) - 1)
        if path == "/dl2cut.bin" and start is not None \
                and start > 300000:
            _dl2cut_attempts[0] += 1
            if _dl2cut_attempts[0] <= 3:
                # cut mid-body: promise the chunk, send
                # a prefix, drop the connection
                piece = body[start:end + 1]
                line = (time.strftime(
                            "%Y-%m-%dT%H:%M:%S ") +
                        f"WEBTEST GET {self.path} -> "
                        f"206 range={rng} CUT "
                        f"attempt={_dl2cut_attempts[0]}\n")
                with open(LOGPATH, "a") as fh:
                    fh.write(line)
                self.send_response(206)
                self.send_header(
                    "Content-Type",
                    "application/octet-stream")
                self.send_header(
                    "Content-Range",
                    f"bytes {start}-{end}/{len(body)}")
                self.send_header("Content-Length",
                                 str(len(piece)))
                self.end_headers()
                try:
                    self.wfile.write(piece[:0])
                    self.wfile.flush()
                except OSError:
                    pass
                self.close_connection = True
                return
        if path == "/dl2slow.bin" and start is not None:
            time.sleep(0.5)
        if start is not None and start >= len(body):
            line = (time.strftime("%Y-%m-%dT%H:%M:%S ") +
                    f"WEBTEST GET {self.path} -> 416 "
                    f"range={rng}\n")
            with open(LOGPATH, "a") as fh:
                fh.write(line)
            self.send_response(416)
            self.send_header(
                "Content-Range",
                f"bytes */{len(body)}")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if start is not None:
            piece = body[start:end + 1]
            status = 206
        else:
            piece = body
            status = 200
        line = (time.strftime("%Y-%m-%dT%H:%M:%S ") +
                f"WEBTEST GET {self.path} -> {status} "
                f"range={rng}\n")
        with open(LOGPATH, "a") as fh:
            fh.write(line)
        self.send_response(status)
        if path == "/dl2name":
            self.send_header("Content-Type", "text/plain")
            # filename* (RFC 5987, UTF-8 percent-encoded
            # 报告文件.txt) must win over filename=
            self.send_header(
                "Content-Disposition",
                "attachment; "
                "filename=\"fallback.txt\"; "
                "filename*=UTF-8''"
                "%E6%8A%A5%E5%91%8A%E6%96%87"
                "%E4%BB%B6.txt")
        else:
            self.send_header(
                "Content-Type", "application/octet-stream")
        if start is not None:
            self.send_header(
                "Content-Range",
                f"bytes {start}-{end}/{len(body)}")
        self.send_header("Content-Length",
                         str(len(piece)))
        self.end_headers()
        self.wfile.write(piece)

    def _cookies(self):
        out = {}
        raw = self.headers.get("Cookie") or ""
        for part in raw.split(";"):
            if "=" in part:
                k, v = part.split("=", 1)
                out[k.strip()] = v.strip()
        return out

    def _log_ck(self, status):
        raw = self.headers.get("Cookie") or "-"
        line = (time.strftime("%Y-%m-%dT%H:%M:%S ") +
                f"WEBTEST GET {self.path} -> {status} "
                f"cookie={raw}\n")
        with open(LOGPATH, "a") as fh:
            fh.write(line)

    def _log_post(self, status, body):
        # FORMS-S1: the raw url-encoded body, verbatim -
        # the host-side evidence the POST leg is checked
        # against byte for byte
        line = (time.strftime("%Y-%m-%dT%H:%M:%S ") +
                f"WEBTEST POST {self.path} -> {status} "
                f"body={body}\n")
        with open(LOGPATH, "a") as fh:
            fh.write(line)

    def _hdecho(self):
        """FETCH-S1: echo the request back as plain text
        so the guest can byte-compare what the server
        actually received: method line, the X-* headers
        (lowercased names, sorted), then either the raw
        body or - for multipart/form-data - the parsed
        fields in document order. The raw request is
        also written to the site log (the wire evidence
        the drive checks). The response carries an
        X-Reply header for the response-header legs."""
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n > 0 else b""
        ctype = self.headers.get("Content-Type") or ""
        lines = [f"method={self.command}"]
        xs = []
        for k, v in self.headers.items():
            if k.lower().startswith("x-"):
                xs.append((k.lower(), v))
        for k, v in sorted(xs):
            lines.append(f"{k}={v}")
        if ctype.startswith("multipart/form-data"):
            lines.append("ct=multipart/form-data")
            bnd = ctype.split("boundary=", 1)[1].strip()
            delim = ("--" + bnd).encode()
            for part in raw.split(delim):
                if part in (b"", b"--\r\n", b"--"):
                    continue
                if part.startswith(b"\r\n"):
                    part = part[2:]
                if part.endswith(b"\r\n"):
                    part = part[:-2]
                head, _, val = part.partition(b"\r\n\r\n")
                name = ""
                for hl in head.decode("utf-8",
                                      "replace").split("\r\n"):
                    if 'name="' in hl:
                        name = hl.split('name="', 1)[1]
                        name = name.split('"', 1)[0]
                lines.append(
                    f"field {name}="
                    f"{val.decode('utf-8', 'replace')}")
        else:
            if ctype:
                lines.append(f"ct={ctype}")
            lines.append(
                f"body={raw.decode('utf-8', 'replace')}")
        text = "\n".join(lines) + "\n"
        logline = (
            time.strftime("%Y-%m-%dT%H:%M:%S ") +
            f"WEBTEST HDECHO {self.command} {self.path} "
            f"ct={ctype} body={raw!r}\n")
        with open(LOGPATH, "a") as fh:
            fh.write(logline)
        out = text.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("X-Reply", "hello-hdr")
        self.send_header("Content-Length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)

    def do_PUT(self):
        if self.path.split("?")[0] == "/hdecho":
            self._hdecho()
            return
        self._log(404)
        self.send_error(404)

    def do_DELETE(self):
        if self.path.split("?")[0] == "/hdecho":
            self._hdecho()
            return
        self._log(404)
        self.send_error(404)

    def do_PATCH(self):
        if self.path.split("?")[0] == "/hdecho":
            self._hdecho()
            return
        self._log(404)
        self.send_error(404)

    def _send_page(self, body, set_cookies=()):
        raw = body.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type",
                         "text/html; charset=utf-8")
        for sc in set_cookies:
            self.send_header("Set-Cookie", sc)
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path.startswith("/cimg/") and \
                path.endswith(".png"):
            try:
                idx = int(path[len("/cimg/"):-len(".png")])
            except ValueError:
                idx = -1
            if 0 <= idx < len(PAR_PNGS):
                body = PAR_PNGS[idx]
                self._log(200)
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Content-Length",
                                 str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
        if path.startswith("/parimg/") and \
                path.endswith(".png"):
            try:
                idx = int(path[len("/parimg/"):-len(".png")])
            except ValueError:
                idx = -1
            if 0 <= idx < len(PAR_PNGS):
                # TCP-S2: the artificial 300 ms delay is
                # the whole point - serial fetch pays it
                # eight times, parallel fetch ~twice.
                time.sleep(0.3)
                body = PAR_PNGS[idx]
                self._log(200)
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Content-Length",
                                 str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
        if path in ("/demo.webm", "/poster.png",
                    "/bad.mp4"):
            body, ctype = {
                "/demo.webm": (DEMO_WEBM, "video/webm"),
                "/poster.png": (POSTER_PNG, "image/png"),
                "/bad.mp4": (BAD_MP4, "video/mp4"),
            }[path]
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length",
                             str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if path in ("/tone.wav", "/tone.mp3",
                    "/tone.ogg", "/celt.opus",
                    "/silk.opus", "/hyb.opus",
                    "/vorbis.ogg", "/v1.ogg",
                    "/v2.ogg", "/v3.ogg",
                    "/bad.flac", "/bad.aac",
                    "/f1.flac", "/f2.flac", "/f3.oga",
                    "/a1.aac", "/a2.m4a", "/a3.aac",
                    "/h1.aac", "/h2.aac", "/h3.m4a",
                    "/vvid.webm", "/lsf2.mp3",
                    "/lsf25.mp3"):
            body, ctype = {
                "/tone.wav": (TONE_WAV, "audio/wav"),
                "/tone.mp3": (TONE_MP3, "audio/mpeg"),
                "/tone.ogg": (VORBIS_OGG, "audio/ogg"),
                "/celt.opus": (CELT_OPUS, "audio/opus"),
                "/silk.opus": (SILK_OPUS, "audio/opus"),
                "/hyb.opus": (HYB_OPUS, "audio/opus"),
                "/vorbis.ogg": (VORBIS_OGG, "audio/ogg"),
                "/v1.ogg": (V1_OGG, "audio/ogg"),
                "/v2.ogg": (V2_OGG, "audio/ogg"),
                "/v3.ogg": (V3_OGG, "audio/ogg"),
                "/bad.flac": (BAD_FLAC, "audio/flac"),
                "/bad.aac": (BAD_AAC, "audio/aac"),
                "/f1.flac": (F1_FLAC, "audio/flac"),
                "/f2.flac": (F2_FLAC, "audio/flac"),
                "/f3.oga": (F3_OGA, "audio/ogg"),
                "/a1.aac": (A1_AAC, "audio/aac"),
                "/a2.m4a": (A2_M4A, "audio/mp4"),
                "/a3.aac": (A3_AAC, "audio/aac"),
                "/h1.aac": (H1_AAC, "audio/aac"),
                "/h2.aac": (H2_AAC, "audio/aac"),
                "/h3.m4a": (H3_M4A, "audio/mp4"),
                "/vvid.webm": (VVID_WEBM, "video/webm"),
                "/lsf2.mp3": (LSF2_MP3, "audio/mpeg"),
                "/lsf25.mp3": (LSF25_MP3, "audio/mpeg"),
            }[path]
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length",
                             str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if path == "/demo.png":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length",
                             str(len(DEMO_PNG)))
            self.end_headers()
            self.wfile.write(DEMO_PNG)
            return
        if path == "/demo.jpg":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length",
                             str(len(DEMO_JPG)))
            self.end_headers()
            self.wfile.write(DEMO_JPG)
            return
        if path == "/demo.webp":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/webp")
            self.send_header("Content-Length",
                             str(len(DEMO_WEBP)))
            self.end_headers()
            self.wfile.write(DEMO_WEBP)
            return
        if path == "/lossless2.webp":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/webp")
            self.send_header("Content-Length",
                             str(len(LOSSLESS2_WEBP)))
            self.end_headers()
            self.wfile.write(LOSSLESS2_WEBP)
            return
        if path == "/alpha2.webp":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/webp")
            self.send_header("Content-Length",
                             str(len(ALPHA2_WEBP)))
            self.end_headers()
            self.wfile.write(ALPHA2_WEBP)
            return
        if path == "/demo-prog.jpg":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length",
                             str(len(DEMO_PROG)))
            self.end_headers()
            self.wfile.write(DEMO_PROG)
            return
        if path == "/demo-arith.jpg":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length",
                             str(len(DEMO_ARITH)))
            self.end_headers()
            self.wfile.write(DEMO_ARITH)
            return
        if path == "/anim.png":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length",
                             str(len(ANIM_PNG)))
            self.end_headers()
            self.wfile.write(ANIM_PNG)
            return
        if path == "/anim.webp":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/webp")
            self.send_header("Content-Length",
                             str(len(ANIM_WEBP)))
            self.end_headers()
            self.wfile.write(ANIM_WEBP)
            return
        if path == "/anim.gif":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/gif")
            self.send_header("Content-Length",
                             str(len(ANIM_GIF)))
            self.end_headers()
            self.wfile.write(ANIM_GIF)
            return
        if path == "/disp.gif":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/gif")
            self.send_header("Content-Length",
                             str(len(DISP_GIF)))
            self.end_headers()
            self.wfile.write(DISP_GIF)
            return
        if path == "/oneframe.gif":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/gif")
            self.send_header("Content-Length",
                             str(len(ONEFRAME_GIF)))
            self.end_headers()
            self.wfile.write(ONEFRAME_GIF)
            return
        if path == "/biganim.gif":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/gif")
            self.send_header("Content-Length",
                             str(len(BIGANIM_GIF)))
            self.end_headers()
            self.wfile.write(BIGANIM_GIF)
            return
        if path == "/big.png":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length",
                             str(len(BIG_PNG)))
            self.end_headers()
            self.wfile.write(BIG_PNG)
            return
        if path == "/dapi.json":
            # JSF-S2 mixed leg: a short 300 ms delay so
            # the http legs overlap the https ones
            time.sleep(0.3)
            self._log(200)
            raw = b'{"via":"http","n":1}'
            self.send_response(200)
            self.send_header("Content-Type",
                             "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return
        if path == "/api.json":
            self._log(200)
            raw = API_JSON.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type",
                             "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return
        if path == "/hdecho":
            self._hdecho()
            return
        if path == "/veryslow.json":
            # FETCH-S1 abort leg: 6 s is far beyond the
            # drive's abort deadline, so the catch marker
            # can only appear if abort() really cancelled
            time.sleep(6)
            self._log(200)
            raw = b'{"slow":"late"}'
            self.send_response(200)
            self.send_header("Content-Type",
                             "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return
        if path == "/slow.json":
            # JS-S3 coexistence leg: the 2.5 s delay keeps
            # the fetch in flight long enough for the
            # drive to tap the counter twice mid-flight
            time.sleep(2.5)
            self._log(200)
            raw = SLOW_JSON.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type",
                             "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return
        if path == "/hello.txt":
            self._log(200)
            raw = HELLO_TXT.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return
        if path == "/sticky":
            have = self._cookies().get("sess") == "alex-s1"
            self._log_ck(200)
            if have:
                self._send_page(STICKY_HAVE)
            else:
                self._send_page(
                    STICKY_NONE,
                    ("sess=alex-s1; Path=/",))
            return
        if path == "/settemp":
            self._log_ck(200)
            self._send_page(
                SETTEMP,
                ("temp=tmp-s1; Path=/; Max-Age=3600",
                 "old=old-s1; Path=/; Max-Age=3600"))
            return
        if path == "/expire":
            self._log_ck(200)
            self._send_page(
                EXPIRE,
                ("temp=tmp-s1; Path=/; Max-Age=0",
                 "old=old-s1; Path=/; "
                 "Expires=Wed, 01 Jan 2020 00:00:00 GMT"))
            return
        if path == "/echo":
            self._log_ck(200)
            self._send_page(_echo_page(self._cookies()))
            return
        if path == "/search":
            # _log keeps self.path whole: the RAW query
            # string is the encoding evidence
            self._log(200)
            qs = urllib.parse.urlsplit(self.path).query
            q = urllib.parse.parse_qs(qs).get("q", [""])[0]
            self._send_page(_search_page(q))
            return
        if path == "/welcome":
            self._log_ck(200)
            if self._cookies().get("auth") == "alex-ok":
                self._send_page(WELCOME_IN)
            else:
                self._send_page(WELCOME_OUT)
            return
        if path == "/redir":
            self._log(302)
            self.send_response(302)
            self.send_header("Location", "/page2.html")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if path == "/hop1":
            self._log(302)
            self.send_response(302)
            self.send_header("Location", "hop2")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if path == "/hop2":
            self._log(302)
            self.send_response(302)
            self.send_header("Location", "/page2.html")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if path == "/dl.html":
            self._log(200)
            self._send_page(DL_PAGE)
            return
        if path == "/dl.bin":
            # DL-S1: a bare binary - no disposition, so
            # the name must come from the URL tail
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type",
                             "application/octet-stream")
            self.send_header("Content-Length",
                             str(len(DL_BIN)))
            self.end_headers()
            self.wfile.write(DL_BIN)
            return
        if path == "/report":
            # DL-S1: text/plain BUT Content-Disposition:
            # attachment with a filename - the header
            # name must win over the URL tail ("report")
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header(
                "Content-Disposition",
                'attachment; filename="report-dl.txt"')
            self.send_header("Content-Length",
                             str(len(DL_REPORT)))
            self.end_headers()
            self.wfile.write(DL_REPORT)
            return
        if path in ("/dl2big.bin", "/dl2huge.bin",
                    "/dl2cut.bin", "/dl2norange.bin",
                    "/dl2slow.bin", "/dl2name"):
            self._dl2(path)
            return
        if path == "/dlbig.bin":
            # DL-S1: over the 64 KiB store cap - the
            # guest must refuse it whole, never land a
            # truncated file
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type",
                             "application/octet-stream")
            self.send_header("Content-Length",
                             str(len(DL_BIG)))
            self.end_headers()
            self.wfile.write(DL_BIG)
            return
        status, body = ROUTES.get(path, (404, NOTFOUND))
        raw = body.encode("utf-8")
        self._log(status)
        self.send_response(status)
        self.send_header("Content-Type",
                         "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_POST(self):
        path = self.path.split("?")[0]
        if path == "/hdecho":
            self._hdecho()
            return
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n > 0 else b""
        body = raw.decode("utf-8", "replace")
        if path == "/canvas2-png":
            # CANVAS-S2: the guest uploads its toDataURL
            # output; the drive decodes it host-side
            up = os.path.join(os.path.dirname(LOGPATH),
                              "canvas2-upload.b64")
            with open(up, "w") as fh:
                fh.write(body)
            self._log_post(200, "canvas2-png %d" % len(body))
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"ok")
            return
        if path == "/apiecho":
            # JS-S3: echo the raw body straight back; the
            # log line is the byte-level evidence
            self._log_post(200, body)
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return
        if path == "/domform":
            params = urllib.parse.parse_qs(body)
            q = (params.get("q") or [""])[0]
            self._log_post(200, body)
            self._send_page(DOMFORM_OK.replace("{q}", q))
            return
        if path == "/fecho":
            # FORMS-S2: the raw body is the evidence
            # (logged verbatim); the page lists the
            # decoded pairs in submission order
            self._log_post(200, body)
            self._send_page(_fecho_page(body))
            return
        if path == "/login":
            params = urllib.parse.parse_qs(body)
            ok = (params.get("user") == ["alex"] and
                  params.get("pass") == ["phoneos"] and
                  params.get("token") == ["tok123"])
            if ok:
                self._log_post(302, body)
                self.send_response(302)
                self.send_header("Set-Cookie",
                                 "auth=alex-ok; Path=/")
                self.send_header("Location", "/welcome")
                self.send_header("Content-Length", "0")
                self.end_headers()
            else:
                # wrong credentials: an honest failure page
                # and NO cookie - the guest must not come
                # away believing it is logged in
                self._log_post(200, body)
                self._send_page(LOGIN_FAIL)
            return
        self._log_post(404, body)
        raw404 = NOTFOUND.encode("utf-8")
        self.send_response(404)
        self.send_header("Content-Type",
                         "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(raw404)))
        self.end_headers()
        self.wfile.write(raw404)


if __name__ == "__main__":
    os.makedirs(os.path.dirname(LOGPATH), exist_ok=True)
    with open(LOGPATH, "a") as fh:
        fh.write(time.strftime("%Y-%m-%dT%H:%M:%S ") +
                 f"web-test-site up on :{PORT}\n")
    ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()
