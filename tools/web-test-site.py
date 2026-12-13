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
# (ffmpeg/libmp3lame, base64); tone.ogg is an OggS
# header stub - the refused-format leg.
MEDIA = """<!DOCTYPE html>
<html><head><title>Media Page</title></head>
<body>
<h1>Audio Element</h1>
<p>WAV 440Hz</p>
<audio id="wav" src="tone.wav" controls></audio>
<p>MP3 660Hz</p>
<audio id="mp3" controls><source src="tone.mp3"></audio>
<p>OGG refused</p>
<audio id="bad" src="tone.ogg" controls></audio>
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
TONE_OGG = b"OggS" + bytes(200)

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
# (silent-playback leg); poster.png = magenta|yellow;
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

ROUTES = {
    "/": (200, INDEX),
    "/media.html": (200, MEDIA),
    "/video.html": (200, VIDEO),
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
                    "/tone.ogg"):
            body, ctype = {
                "/tone.wav": (TONE_WAV, "audio/wav"),
                "/tone.mp3": (TONE_MP3, "audio/mpeg"),
                "/tone.ogg": (TONE_OGG, "audio/ogg"),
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
