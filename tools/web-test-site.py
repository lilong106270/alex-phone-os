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
console.log("gcs5=" + (g1.getPropertyValue("margin-top") === "" ? "empty" : "bad"));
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

ROUTES = {
    "/": (200, INDEX),
    "/index.html": (200, INDEX),
    "/page2.html": (200, PAGE2),
    "/style.html": (200, STYLE),
    "/par.html": (200, PAR),
    "/form.html": (200, FORM),
    "/form2.html": (200, FORM2),
    "/saveimg.html": (200, SAVEIMG),
    "/js.html": (200, JSMAIN),
    "/jsnav.html": (200, JSNAV),
    "/jsloop.html": (200, JSLOOP),
    "/jsext.html": (200, JSEXT),
    "/jsdom.html": (200, JSDOM),
    "/dom3.html": (200, DOM3),
    "/js4.html": (200, JS4),
    "/jsnet.html": (200, JSNET),
    "/jsmix.html": (200, JSMIX),
    "/jsfetch.html": (200, JSFETCH),
    "/ws.html": (200, WS),
    "/wss.html": (200, WSS),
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
    "/css9a.html": (200, CSS9A),
    "/css9b.html": (200, CSS9B),
    "/css9c.html": (200, CSS9C),
    "/css9d.html": (200, CSS9D),
    "/tbl1.html": (200, TBL1),
    "/tbl2.html": (200, TBL2),
    "/tbl3.html": (200, TBL3),
    "/anim.html": (200, ANIM_HTML),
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
        if path == "/demo-prog.jpg":
            self._log(200)
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length",
                             str(len(DEMO_PROG)))
            self.end_headers()
            self.wfile.write(DEMO_PROG)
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
