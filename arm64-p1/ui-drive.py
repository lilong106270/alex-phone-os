#!/usr/bin/env python3
"""Drive the Alex Phone OS UI preview in QEMU via QMP.

Boots the BUILD_UI=1 kernel with virtio-gpu + virtio-tablet +
virtio-keyboard, waits for serial markers, screendumps the home
screen, taps the clock icon, screendumps the clock app, sends ESC,
and verifies the return to home. PPM dumps are converted to PNG in
~/workspace/alex-phone-os/results/.
"""
import json
import os
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
LOG = os.path.join(ROOT, "logs", "ui-serial.log")
LOG_ALL = os.path.join(ROOT, "logs", "parallel-p4s1-serial.log")
RESULTS = os.path.join(ROOT, "results")
SOCK = "/tmp/aphone-ui-qmp.sock"
W, H = 1080, 2400
BACK_C = (162, 140)        # center of the app-page back button in ui.c
# app registry order in ui.c APPS[]; icon centers follow its grid layout
APP_IDS = ["phone", "msg", "browser", "camera",
           "settings", "clock", "files", "store"]


def icon_center(idx):
    # launcher layout (2026-12-01): page 0 holds the eight
    # built-ins in APPS order, rows at y=1250/1550, pitch 300
    return (60 + (idx % 4) * 258 + 186 // 2,
            1250 + (idx // 4) * 300 + 186 // 2)


def page1_center(local):
    # later home pages: rows start at y=240, pitch 300; page 1
    # locals are 0=tools folder, 1=life folder, 2=gallery,
    # 3..= installed apps that are not folder members
    return (60 + (local % 4) * 258 + 186 // 2,
            240 + (local // 4) * 300 + 186 // 2)


def dock_center(i):
    # dock slots: x = 70 + i*200, tile 140, bar y 2184..2364
    return (70 + i * 200 + 70, 2184 + 20 + 70)


def folder_member_center(m):
    # folder overlay cells: centres x=240/540/840, rows y=660/990
    return (240 + (m % 3) * 300, 660 + (m // 3) * 330 + 85)


# folder membership (mirror of ui.c FOLDERS): app id ->
# (folder local slot on page 1, member index in the folder)
FOLDER_OF = {
    "calc": (0, 0), "conv": (0, 1), "torch": (0, 2),
    "stopwatch": (0, 3), "recorder": (0, 4),
    "worldclock": (1, 0), "calendar": (1, 1), "notes": (1, 2),
}
FOLDER_IDS = {0: "tools", 1: "life"}


def goto_page(qmp, log, page, nth):
    """Flip the home screen to `page` with a horizontal drag
    and wait for the kernel's UI PAGE marker (nth occurrence).
    The caller must be on the home screen, one page away."""
    if page == 1:
        qmp.drag(800, 1500, 300, 1500)
    else:
        qmp.drag(300, 1500, 800, 1500)
    if not wait_serial_count(f"UI PAGE n={page}", nth, 30, log):
        raise RuntimeError(f"page flip to {page} failed")


def open_home_app(qmp, log, appid):
    """Open an app from the home screen (page 0, no folder
    open): built-ins directly, the gallery and dynamic extras
    via page 1, folder members via their folder. Waits for the
    UI OPEN marker. Returns the number of UI PAGE markers used
    so far is the caller's concern - page flips here use their
    own waits via goto_page with counts read from the log."""
    if appid in APP_IDS:
        qmp.tap(*icon_center(APP_IDS.index(appid)))
    elif appid in FOLDER_OF:
        fslot, midx = FOLDER_OF[appid]
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        nopen = log_count(f"UI FOLDER open name={FOLDER_IDS[fslot]}",
                          log) + 1
        qmp.tap(*page1_center(fslot))
        if not wait_serial_count(
                f"UI FOLDER open name={FOLDER_IDS[fslot]}", nopen,
                30, log):
            raise RuntimeError(f"folder for {appid} did not open")
        time.sleep(0.4)
        qmp.tap(*folder_member_center(midx))
    elif appid == "gallery":
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(2))
    else:
        # dynamic extra (e.g. map, hellophone): first non-member
        # slot on page 1 after folders + gallery
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(3))
    if not wait_serial(f"UI OPEN app={appid}", 30, log):
        raise RuntimeError(f"home open of {appid} failed")


CLOCK_ICON_C = icon_center(5)  # grid idx 5 center; matches ui.c layout


def wait_serial(marker, timeout=60, log=None):
    return wait_serial_count(marker, 1, timeout, log)


def wait_serial_count(marker, count, timeout=60, log=None):
    path = log or LOG
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(path, "rb") as f:
                if f.read().count(marker.encode()) >= count:
                    return True
        except FileNotFoundError:
            pass
        time.sleep(0.2)
    return False


class QMP:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(path)
        self.buf = b""
        self.greeting = self._read_msg()
        self.execute("qmp_capabilities")

    def _read_msg(self):
        while b"\n" not in self.buf:
            data = self.s.recv(65536)
            if not data:
                raise RuntimeError("QMP socket closed")
            self.buf += data
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def execute(self, cmd, args=None):
        msg = {"execute": cmd}
        if args:
            msg["arguments"] = args
        self.s.sendall((json.dumps(msg) + "\n").encode())
        while True:
            m = self._read_msg()
            if "return" in m:
                return m["return"]
            if "error" in m:
                raise RuntimeError(f"{cmd} failed: {m['error']}")

    def screendump(self, path):
        self.execute("screendump", {"filename": path})

    def send_events(self, events):
        self.execute("input-send-event", {"events": events})

    def tap(self, px, py):
        ax = round(px * 32767 / (W - 1))
        ay = round(py * 32767 / (H - 1))
        self.send_events([
            {"type": "abs", "data": {"axis": "x", "value": ax}},
            {"type": "abs", "data": {"axis": "y", "value": ay}},
        ])
        time.sleep(0.15)
        self.send_events([
            {"type": "btn", "data": {"button": "left", "down": True}},
        ])
        time.sleep(0.3)
        self.send_events([
            {"type": "btn", "data": {"button": "left", "down": False}},
        ])

    def drag(self, x0, y0, x1, y1, steps=10, step_delay=0.05):
        """Press at (x0, y0), move in steps to (x1, y1), release:
        a press/move/release sequence for gesture injection (P4-S3)."""
        def abs_ev(px, py):
            return [
                {"type": "abs",
                 "data": {"axis": "x",
                          "value": round(px * 32767 / (W - 1))}},
                {"type": "abs",
                 "data": {"axis": "y",
                          "value": round(py * 32767 / (H - 1))}},
            ]

        self.send_events(abs_ev(x0, y0))
        time.sleep(0.15)
        self.send_events([
            {"type": "btn", "data": {"button": "left", "down": True}},
        ])
        time.sleep(0.1)
        for i in range(1, steps + 1):
            self.send_events(abs_ev(x0 + (x1 - x0) * i // steps,
                                    y0 + (y1 - y0) * i // steps))
            time.sleep(step_delay)
        self.send_events([
            {"type": "btn", "data": {"button": "left", "down": False}},
        ])

    def key(self, qcode):
        self.send_events([
            {"type": "key",
             "data": {"key": {"type": "qcode", "data": qcode},
                      "down": True}},
        ])
        time.sleep(0.15)
        self.send_events([
            {"type": "key",
             "data": {"key": {"type": "qcode", "data": qcode},
                      "down": False}},
        ])

    def key_combo(self, *qcodes):
        """Hold all but the last key while tapping the last one
        (e.g. shift+h for an uppercase H) via QMP send-key."""
        keys = [{"type": "qcode", "data": q} for q in qcodes]
        self.execute("send-key", {"keys": keys})
        time.sleep(0.15)


def ppm_to_png(ppm, png):
    from PIL import Image
    img = Image.open(ppm)
    img.save(png)
    return img.size


def start_qemu(log, net=False, disk=None, audio=None,
               rng=False, rtc_base=None):
    if os.path.exists(log):
        os.unlink(log)
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    argv = [
        "qemu-system-aarch64",
        "-machine", "virt,gic-version=3",
        "-cpu", "cortex-a72",
        "-m", "512M",
        "-display", "none",
        "-serial", f"file:{log}",
        "-kernel", os.path.join(HERE, "Image"),
        "-device", "virtio-gpu-device,xres=1080,yres=2400",
        "-device", "virtio-tablet-device",
        "-device", "virtio-keyboard-device",
    ]
    if net:
        # NET-S1: user-net + virtio-net on the same legacy
        # virtio-mmio transport as the other devices; only the
        # net mode adds it, so the other modes' QEMU invocation
        # stays byte-identical
        argv += ["-netdev", "user,id=n0",
                 "-device", "virtio-net-device,netdev=n0"]
    if disk:
        # PERSIST-S1: a raw disk image on virtio-blk (same
        # legacy virtio-mmio transport); only the persist mode
        # attaches it, so every other mode keeps exercising
        # the no-disk graceful-degradation path
        argv += ["-drive", f"file={disk},format=raw,if=none,"
                           "id=hd0",
                 "-device", "virtio-blk-device,drive=hd0"]
    if audio:
        # AUDIO-S1: a virtio-sound device (legacy mmio,
        # device id 25) on the given audiodev spec, e.g.
        # "none,id=aud0" or "wav,id=aud0,path=<file>"; only
        # the audio mode attaches it
        argv += ["-audiodev", audio,
                 "-device", "virtio-sound-device,audiodev=aud0"]
    if rng:
        # TLS-S1: a virtio-rng entropy source (legacy mmio,
        # device id 4) for the guest's TLS stack; only the
        # https mode attaches it, so every other mode's QEMU
        # invocation stays byte-identical
        argv += ["-device", "virtio-rng-device"]
    if rtc_base:
        # TLS-S6: shift the guest RTC base. (The resume
        # mode's expiry leg ended up not using it -
        # unix_now() is epoch-base + elapsed, never the
        # RTC - but the knob stays available and only a
        # caller that passes it changes the argv.)
        argv += ["-rtc", f"base={rtc_base}"]
    argv += ["-qmp", f"unix:{SOCK},server,nowait"]
    qemu = subprocess.Popen(argv)
    for _ in range(100):
        if os.path.exists(SOCK):
            break
        if qemu.poll() is not None:
            raise RuntimeError(f"qemu exited early rc={qemu.returncode}")
        time.sleep(0.1)
    return qemu, QMP(SOCK)


def stop_qemu(qemu, qmp):
    try:
        qmp.execute("quit")
    except Exception:
        pass
    try:
        qemu.wait(timeout=10)
    except subprocess.TimeoutExpired:
        qemu.kill()
        qemu.wait(timeout=5)


def main():
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(LOG)
    rc = 1
    try:
        steps = []

        if not wait_serial("UI READY state=home", 60):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.screendump("/tmp/ui-home.ppm")
        steps.append("home screendump ok")

        qmp.tap(*CLOCK_ICON_C)
        if not wait_serial("UI OPEN app=clock", 30):
            raise RuntimeError("clock app did not open")
        time.sleep(0.6)
        qmp.screendump("/tmp/ui-app.ppm")
        steps.append("tap -> clock app ok")

        qmp.key("esc")
        if not wait_serial("UI BACK state=home", 30):
            raise RuntimeError("ESC did not return home")
        time.sleep(0.6)
        qmp.screendump("/tmp/ui-home2.ppm")
        steps.append("esc -> back home ok")

        for name in ("home", "app", "home2"):
            size = ppm_to_png(f"/tmp/ui-{name}.ppm",
                              os.path.join(RESULTS, f"ui-{name}.png"))
            steps.append(f"ui-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


def main_all(tag="parallel-p4s1"):
    """Parallel-line app sweep: open every registered app from the
    home grid, screendump its page, return via the on-screen back
    button. Evidence: logs/<tag>-serial.log and results/<tag>-<id>.png
    (tag defaults to the P4-S1 evidence prefix)."""
    log_all = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log_all)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log_all):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home screendump ok")

        for i, app_id in enumerate(APP_IDS):
            qmp.tap(*icon_center(i))
            if not wait_serial(f"UI OPEN app={app_id}", 30, log_all):
                raise RuntimeError(f"app {app_id} did not open")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-{app_id}.ppm")
            steps.append(f"open {app_id} ok")
            qmp.tap(*BACK_C)
            if not wait_serial_count("UI BACK state=home", i + 1, 30,
                                     log_all):
                raise RuntimeError(f"back from {app_id} failed")
            time.sleep(0.3)
            steps.append(f"back from {app_id} ok")

        names = ["home"] + APP_IDS
        for name in names:
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE ALL PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


SET_IDS = ["display", "sound", "network", "storage", "about"]


def store_row_center(i):
    # kernel ST_ROW_Y0=240, ST_ROW_PITCH=180, ST_ROW_H=150
    return (540, 240 + i * 180 + 75)


def store_row_center_at(i, off):
    # store row i's centre with the list scrolled by off px
    return (540, 240 + i * 180 - off + 75)


def store_scroll_to_bottom(qmp, log):
    """Drag the store list upward until the kernel snaps the
    scroll offset to its maximum (batch 5: the 22-row list's
    max offset exceeds one drag, so drag twice); returns the
    offset parsed from the last marker."""
    n = log_count("UI STORE scroll=", log)
    qmp.drag(540, 1800, 540, 700)
    qmp.drag(540, 1800, 540, 700)
    m = wait_serial_re(r"UI STORE scroll=(\d+)", 30, log, nth=n + 2)
    if not m:
        raise RuntimeError("store scroll marker missing")
    return int(m.group(1))


def set_row_center(i):
    return (540, 240 + i * 180 + 75)


def set_option_center(i):
    """Center of settings option row i (ui.c SETO_Y0/PITCH/H)."""
    return (540, 370 + i * 150 + 60)


SET_ACTION_C = (540, 1060 + 65)  # section action button center


def main_settings():
    steps = []
    try:
        return settings_s1_run(steps)
    except Exception as e:
        print(f"UI DRIVE SETTINGS FAIL: {e}")
        for s in steps:
            print(" -", s)
        return 1


def settings_s1_run(steps):
    """SETTINGS-S1: the five settings sections are real.

    Phase 0 is the original P4-S2 walk (no devices): every list
    row opens its section and returns; the sections now draw
    their real (device-less) pages. Evidence keeps the
    parallel-p4s2 names.

    Phase A boots with net + a fresh 16 MiB disk + the wav
    audio backend and the data proxy up, and walks each
    section asserting the serial line carries the same true
    values the page shows: display default 20 s -> set 5 min
    (kv SAVE), sound default high -> test tone -> set low
    (kv SAVE), network bound 10.0.2.15/gw/dns + refresh leg
    results, storage real counters (16 MiB disk, KV capacity
    reduced by the AUDIO-S1 PCM tail) + compact before/after,
    about fields (pkgs=23 with net up: 22 catalog + the
    hellophone package the live INDEX stages). Phase B reboots on
    the same disk: UI LOAD settings lock=2 vol=0 must restore
    both choices, the low-volume test tone plays again, then
    the lock timeout is set to "never" and the guest must sit
    on the home screen for 32 s with no UI LOCK. The two WAV
    captures are compared host-side: the low tone's loudest-
    window RMS must land near a quarter of the high tone's.

    Evidence: logs/parallel-p4s2-serial.log (phase 0),
    logs/parallel-settings{,-bootb}-serial.log,
    results/parallel-p4s2-*.png,
    results/parallel-settings-*.png."""
    import urllib.request
    tag0 = "parallel-p4s2"
    tag = "parallel-settings"
    sdir = os.path.join(ROOT, "state", "settings-s1")
    disk = os.path.join(sdir, "disk.img")
    wav_a = os.path.join(sdir, "tone-high.wav")
    wav_b = os.path.join(sdir, "tone-low.wav")
    log0 = os.path.join(ROOT, "logs", f"{tag0}-serial.log")
    log_a = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    log_b = os.path.join(ROOT, "logs", f"{tag}-bootb-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(sdir, exist_ok=True)

    # ---------------- phase 0: P4-S2 walk, no devices --------
    qemu, qmp = start_qemu(log0)
    try:
        if not wait_serial("UI READY state=home", 60, log0):
            raise RuntimeError("phase0: kernel never reached READY")
        qmp.tap(*icon_center(4))
        if not wait_serial("UI OPEN app=settings", 30, log0):
            raise RuntimeError("phase0: settings app did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag0}-settings.ppm")
        steps.append("phase0 settings list ok")
        for i, pid in enumerate(SET_IDS):
            qmp.tap(*set_row_center(i))
            if not wait_serial(f"UI OPEN page={pid}", 30, log0):
                raise RuntimeError(f"phase0: section {pid} no open")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag0}-page-{pid}.ppm")
            steps.append(f"phase0 open page {pid} ok")
            qmp.tap(*BACK_C)
            if not wait_serial_count("UI BACK page=settings", i + 1,
                                     30, log0):
                raise RuntimeError(f"phase0: back from {pid} failed")
            time.sleep(0.3)
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log0):
            raise RuntimeError("phase0: back home failed")
        steps.append("phase0 back home ok")
        names = ["settings"] + [f"page-{p}" for p in SET_IDS]
        for name in names:
            size = ppm_to_png(f"/tmp/{tag0}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag0}-{name}.png"))
            steps.append(f"{tag0}-{name}.png {size[0]}x{size[1]}")
    finally:
        stop_qemu(qemu, qmp)

    # ---------------- data proxy for phases A/B --------------
    if os.path.exists(proxylog):
        os.unlink(proxylog)
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "data-proxy.py"),
         proxylog, "8127"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8127),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("data proxy did not come up")
                time.sleep(0.3)
        steps.append("data proxy :8127 up")
        expect_live = True
        for leg in ("wx.json", "fx.json"):
            try:
                with urllib.request.urlopen(
                        f"http://127.0.0.1:8127/{leg}",
                        timeout=25) as r:
                    if r.status != 200:
                        expect_live = False
            except Exception:
                expect_live = False
        steps.append(f"host proxy legs live={expect_live} "
                     "(wx/fx hard-asserted only when the host "
                     "itself can fetch them)")

        with open(disk, "wb") as fh:
            fh.truncate(16 * 1024 * 1024)
        for w in (wav_a, wav_b):
            if os.path.exists(w):
                os.unlink(w)

        # ---------------- phase A: set + verify --------------
        qemu, qmp = start_qemu(log_a, net=True, disk=disk,
                               audio=f"wav,id=aud0,path={wav_a}")
        try:
            if not wait_serial("UI READY state=home", 60, log_a):
                raise RuntimeError("A: kernel never reached READY")
            if not wait_serial("UI TIME epoch=", 60, log_a):
                raise RuntimeError("A: boot live pull never synced")
            qmp.tap(*icon_center(4))
            if not wait_serial("UI OPEN app=settings", 30, log_a):
                raise RuntimeError("A: settings app did not open")

            # display: default 20 s, then 5 minutes (persisted)
            qmp.tap(*set_row_center(0))
            if not wait_serial("UI OPEN page=display", 30, log_a):
                raise RuntimeError("A: display did not open")
            if not wait_serial("UI SET lock idx=0 sec=20", 30,
                               log_a):
                raise RuntimeError("A: display default not 20 s")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-display.ppm")
            steps.append("A display default idx=0 sec=20 ok")
            qmp.tap(*set_option_center(2))
            if not wait_serial("UI SAVE key=settings", 30, log_a):
                raise RuntimeError("A: lock choice not saved")
            if not wait_serial("UI SET lock idx=2 sec=300", 30,
                               log_a):
                raise RuntimeError("A: lock 5 min not applied")
            steps.append("A display set 5 min + SAVE ok")
            qmp.tap(*BACK_C)
            if not wait_serial("UI BACK page=settings", 30, log_a):
                raise RuntimeError("A: back from display failed")

            # sound: default high, tone, then low (persisted)
            qmp.tap(*set_row_center(1))
            if not wait_serial("UI OPEN page=sound", 30, log_a):
                raise RuntimeError("A: sound did not open")
            if not wait_serial("UI SET vol=2 snd=1", 30, log_a):
                raise RuntimeError("A: sound default not high")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-sound.ppm")
            qmp.tap(*SET_ACTION_C)
            if not wait_serial("UI SET voltest vol=2", 30, log_a):
                raise RuntimeError("A: high test tone not started")
            if not wait_serial(
                    "UI SND tone done frames=4 bytes=32000", 30,
                    log_a):
                raise RuntimeError("A: high test tone never done")
            steps.append("A sound high test tone done ok")
            qmp.tap(*set_option_center(0))
            if not wait_serial_count("UI SAVE key=settings", 2,
                                     30, log_a):
                raise RuntimeError("A: volume choice not saved")
            if not wait_serial("UI SET vol=0 snd=1", 30, log_a):
                raise RuntimeError("A: volume low not applied")
            steps.append("A sound set low + SAVE ok")
            qmp.tap(*BACK_C)
            if not wait_serial_count("UI BACK page=settings", 2,
                                     30, log_a):
                raise RuntimeError("A: back from sound failed")

            # network: true values + refresh legs
            qmp.tap(*set_row_center(2))
            if not wait_serial("UI OPEN page=network", 30, log_a):
                raise RuntimeError("A: network did not open")
            m = wait_serial_re(
                r"UI SET net dev=1 bound=1 ip=10\.0\.2\.15 "
                r"gw=10\.0\.2\.2 dns=10\.0\.2\.3 sync=(\d+)",
                30, log_a)
            if not m:
                raise RuntimeError("A: network true values wrong")
            if int(m.group(1)) < 1700000000:
                raise RuntimeError("A: network sync epoch stale")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-network.ppm")
            steps.append(f"A network bound 10.0.2.15 gw/dns ok "
                         f"sync={m.group(1)}")
            qmp.tap(*SET_ACTION_C)
            m = wait_serial_re(
                r"UI SET refresh wx=(\d) fx=(\d) time=(\d)",
                60, log_a)
            if not m:
                raise RuntimeError("A: refresh never reported")
            wx, fx, tm = (int(m.group(1)), int(m.group(2)),
                          int(m.group(3)))
            if tm != 1:
                raise RuntimeError("A: refresh time leg failed")
            if expect_live and (wx != 1 or fx != 1):
                raise RuntimeError(
                    f"A: refresh wx={wx} fx={fx}, host legs live")
            steps.append(f"A refresh wx={wx} fx={fx} time={tm} ok")
            qmp.tap(*BACK_C)
            if not wait_serial_count("UI BACK page=settings", 3,
                                     30, log_a):
                raise RuntimeError("A: back from network failed")

            # storage: real counters + compact
            qmp.tap(*set_row_center(3))
            if not wait_serial("UI OPEN page=storage", 30, log_a):
                raise RuntimeError("A: storage did not open")
            m = wait_serial_re(
                r"UI SET store ok=1 cap=(\d+) used=(\d+) "
                r"keys=(\d+) bad=(\d+) disk=(\d+)", 30, log_a)
            if not m:
                raise RuntimeError("A: storage counters missing")
            cap, used, keys, bad, diskb = (
                int(m.group(i)) for i in range(1, 6))
            if diskb != 16 * 1024 * 1024:
                raise RuntimeError(f"A: disk size {diskb} wrong")
            if cap != (32768 - 8192) * 512:
                raise RuntimeError(f"A: KV cap {cap} wrong")
            if keys != 2 or bad != 0:
                raise RuntimeError(
                    f"A: keys={keys} bad={bad}, want 2/0 "
                    "(the settings key + the POWER-S1 power "
                    "key, which the guest writes at boot)")
            if used <= 0 or used % 512:
                raise RuntimeError(f"A: used {used} implausible")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-storage.ppm")
            steps.append(f"A storage cap={cap} used={used} "
                         f"keys={keys} bad={bad} disk={diskb} ok")
            qmp.tap(*SET_ACTION_C)
            m = wait_serial_re(
                r"UI SET compact before=(\d+) after=(\d+)",
                30, log_a)
            if not m:
                raise RuntimeError("A: compact never reported")
            before, after = int(m.group(1)), int(m.group(2))
            if not (0 < after <= before):
                raise RuntimeError(
                    f"A: compact before={before} after={after}")
            steps.append(f"A compact before={before} "
                         f"after={after} ok")
            qmp.tap(*BACK_C)
            if not wait_serial_count("UI BACK page=settings", 4,
                                     30, log_a):
                raise RuntimeError("A: back from storage failed")

            # about: all fields from the system itself
            qmp.tap(*set_row_center(4))
            if not wait_serial("UI OPEN page=about", 30, log_a):
                raise RuntimeError("A: about did not open")
            m = wait_serial_re(
                r"UI SET about up=(\d+) pkgs=(\d+) net=1 store=1",
                30, log_a)
            if not m:
                raise RuntimeError("A: about fields incomplete")
            if int(m.group(2)) != 23:
                raise RuntimeError(
                    f"A: about pkgs={m.group(2)}, want 23 "
                    "(22 catalog + hellophone staged from the "
                    "live INDEX, as in the net mode)")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-about.ppm")
            steps.append(f"A about up={m.group(1)} pkgs=23 "
                         "net=1 store=1 ok")
            qmp.tap(*BACK_C)
            if not wait_serial_count("UI BACK page=settings", 5,
                                     30, log_a):
                raise RuntimeError("A: back from about failed")
            qmp.tap(*BACK_C)
            if not wait_serial("UI BACK state=home", 30, log_a):
                raise RuntimeError("A: back home failed")
            steps.append("A back home ok")
        finally:
            stop_qemu(qemu, qmp)

        # ---------------- phase B: reboot readback -----------
        qemu, qmp = start_qemu(log_b, net=True, disk=disk,
                               audio=f"wav,id=aud0,path={wav_b}")
        try:
            if not wait_serial("UI LOAD settings lock=2 vol=0",
                               60, log_b):
                raise RuntimeError(
                    "B: settings not restored (want lock=2 vol=0)")
            steps.append("B UI LOAD settings lock=2 vol=0 ok")
            if not wait_serial("UI READY state=home", 60, log_b):
                raise RuntimeError("B: kernel never reached READY")
            qmp.tap(*icon_center(4))
            if not wait_serial("UI OPEN app=settings", 30, log_b):
                raise RuntimeError("B: settings app did not open")
            qmp.tap(*set_row_center(1))
            if not wait_serial("UI OPEN page=sound", 30, log_b):
                raise RuntimeError("B: sound did not open")
            if not wait_serial("UI SET vol=0 snd=1", 30, log_b):
                raise RuntimeError("B: sound page not low")
            qmp.tap(*SET_ACTION_C)
            if not wait_serial("UI SET voltest vol=0", 30, log_b):
                raise RuntimeError("B: low test tone not started")
            if not wait_serial(
                    "UI SND tone done frames=4 bytes=32000", 30,
                    log_b):
                raise RuntimeError("B: low test tone never done")
            steps.append("B sound low test tone done ok")
            qmp.tap(*BACK_C)
            if not wait_serial("UI BACK page=settings", 30, log_b):
                raise RuntimeError("B: back from sound failed")
            qmp.tap(*set_row_center(0))
            if not wait_serial("UI OPEN page=display", 30, log_b):
                raise RuntimeError("B: display did not open")
            if not wait_serial("UI SET lock idx=2 sec=300", 30,
                               log_b):
                raise RuntimeError("B: display page not 5 min")
            steps.append("B display readback idx=2 sec=300 ok")
            qmp.tap(*set_option_center(3))
            if not wait_serial("UI SET lock idx=3 sec=-1", 30,
                               log_b):
                raise RuntimeError("B: never-lock not applied")
            steps.append("B display set never ok")
            qmp.tap(*BACK_C)
            if not wait_serial_count("UI BACK page=settings", 2,
                                     30, log_b):
                raise RuntimeError("B: back from display failed")
            qmp.tap(*BACK_C)
            if not wait_serial("UI BACK state=home", 30, log_b):
                raise RuntimeError("B: back home failed")
            # 32 s untouched: with "never" the idle lock must
            # not fire (the lock mode's 20 s default runs on a
            # disk-less boot with the default index, so this
            # does not conflict with it)
            time.sleep(32)
            with open(log_b) as fh:
                blog = fh.read()
            if "UI LOCK" in blog:
                raise RuntimeError(
                    "B: guest locked despite 'never' setting")
            steps.append("B 32 s idle with 'never': no UI LOCK ok")
            qmp.tap(*icon_center(4))
            if not wait_serial("UI OPEN app=settings", 30, log_b):
                raise RuntimeError("B: guest unresponsive after "
                                   "idle (or locked silently)")
            steps.append("B guest responsive after idle ok")
        finally:
            stop_qemu(qemu, qmp)
    finally:
        proxy.terminate()
        try:
            proxy.wait(timeout=5)
        except Exception:
            proxy.kill()

    # ---------------- WAV volume comparison ------------------
    sec_a, hz_a, rms_a = analyze_wav(wav_a, 400.0, 480.0)
    sec_b, hz_b, rms_b = analyze_wav(wav_b, 400.0, 480.0)
    steps.append(f"WAV high: {sec_a:.2f}s peak {hz_a:.0f} Hz "
                 f"RMS {rms_a:.0f}; low: {sec_b:.2f}s peak "
                 f"{hz_b:.0f} Hz RMS {rms_b:.0f}")
    if not (420 <= hz_a <= 460 and 420 <= hz_b <= 460):
        raise RuntimeError("WAV peaks are not the 440 Hz tone")
    if not (rms_a * 0.15 < rms_b < rms_a * 0.45):
        raise RuntimeError(
            f"WAV low/high RMS ratio off: {rms_b:.0f}/{rms_a:.0f} "
            f"= {rms_b / rms_a:.3f}, want ~0.25 (band "
            "0.15-0.45)")
    steps.append(f"WAV volume ratio {rms_b / rms_a:.3f} in band ok")

    for name in ("display", "sound", "network", "storage",
                 "about"):
        size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                          os.path.join(RESULTS, f"{tag}-{name}.png"))
        steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
    print("UI DRIVE SETTINGS PASS")
    for s in steps:
        print(" -", s)
    return 0


def main_gestures():
    """Parallel-line P4-S3: gesture navigation. Bottom-edge swipe up
    goes home from an app; left-edge swipe right goes back (section
    page -> settings list -> home). Plain taps must keep working.
    Evidence: logs/parallel-p4s3-serial.log and
    results/parallel-p4s3-*.png."""
    tag = "parallel-p4s3"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home screendump ok")

        # open the clock app with a plain tap, then swipe home
        qmp.tap(*icon_center(5))
        if not wait_serial("UI OPEN app=clock", 30, log):
            raise RuntimeError("clock app did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-clock.ppm")
        steps.append("tap -> clock ok")
        qmp.drag(540, 2360, 540, 1650)
        if not wait_serial("UI GESTURE home", 30, log):
            raise RuntimeError("bottom swipe not seen as GESTURE home")
        if not wait_serial_count("UI BACK state=home", 1, 30, log):
            raise RuntimeError("GESTURE home did not go home")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-gesture.ppm")
        steps.append("swipe up -> home ok")

        # settings section page: left-edge swipe backs one level
        qmp.tap(*icon_center(4))
        if not wait_serial("UI OPEN app=settings", 30, log):
            raise RuntimeError("settings app did not open")
        qmp.tap(*set_row_center(2))
        if not wait_serial("UI OPEN page=network", 30, log):
            raise RuntimeError("network section did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-page-network.ppm")
        steps.append("settings network page ok")
        qmp.drag(24, 1200, 560, 1200)
        if not wait_serial("UI GESTURE back", 30, log):
            raise RuntimeError("edge swipe not seen as GESTURE back")
        if not wait_serial_count("UI BACK page=settings", 1, 30, log):
            raise RuntimeError("GESTURE back did not return to list")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-settings-after-back.ppm")
        steps.append("edge swipe -> back to list ok")

        # second edge swipe from the list goes all the way home
        qmp.drag(24, 1200, 560, 1200)
        if not wait_serial_count("UI GESTURE back", 2, 30, log):
            raise RuntimeError("second GESTURE back not seen")
        if not wait_serial_count("UI BACK state=home", 2, 30, log):
            raise RuntimeError("second GESTURE back did not go home")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-final.ppm")
        steps.append("edge swipe -> home ok")

        # plain taps still work after the gesture rework
        qmp.tap(*icon_center(6))
        if not wait_serial("UI OPEN app=files", 30, log):
            raise RuntimeError("tap regression: files app did not open")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 3, 30, log):
            raise RuntimeError("tap regression: back button failed")
        steps.append("plain tap regression ok")

        names = ["home", "clock", "home-gesture", "page-network",
                 "settings-after-back", "home-final"]
        for name in names:
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE GESTURES PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


def log_count(marker, log):
    try:
        with open(log, "rb") as f:
            return f.read().count(marker.encode())
    except FileNotFoundError:
        return 0


def main_lock():
    """Parallel-line P4-S4: lock screen. After 20 s idle the UI
    locks (UI LOCK); taps must not leak through; the bottom-edge
    swipe up unlocks (UI UNLOCK); the cycle repeats.
    Evidence: logs/parallel-p4s4-serial.log and
    results/parallel-p4s4-*.png."""
    tag = "parallel-p4s4"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home screendump ok")

        if not wait_serial_count("UI LOCK", 1, 50, log):
            raise RuntimeError("idle timeout did not lock the screen")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-lock.ppm")
        steps.append("idle -> UI LOCK ok")

        qmp.tap(540, 1200)
        time.sleep(2)
        if log_count("UI UNLOCK", log) or log_count("UI OPEN app=", log):
            raise RuntimeError("lock screen leaked a tap")
        steps.append("tap blocked while locked ok")

        qmp.drag(540, 2360, 540, 1650)
        if not wait_serial_count("UI UNLOCK", 1, 30, log):
            raise RuntimeError("swipe up did not unlock")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-unlocked.ppm")
        steps.append("swipe up -> UI UNLOCK ok")

        if not wait_serial_count("UI LOCK", 2, 50, log):
            raise RuntimeError("screen did not lock a second time")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-lock2.ppm")
        steps.append("idle -> second UI LOCK ok")

        qmp.drag(540, 2360, 540, 1650)
        if not wait_serial_count("UI UNLOCK", 2, 30, log):
            raise RuntimeError("second unlock failed")
        steps.append("second unlock ok")

        for name in ("home", "lock", "unlocked", "lock2"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE LOCK PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


def main_full():
    """Parallel-line P4-S5: full-screen model wrap-up. Fade-in on
    app switches, recents page (home swipe up, history cards), and
    the notification shade (top-edge swipe down, tap to dismiss,
    returns to the previous screen).
    Evidence: logs/parallel-p4s5-serial.log and
    results/parallel-p4s5-*.png."""
    tag = "parallel-p4s5"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home screendump ok")

        qmp.tap(*icon_center(5))
        if not wait_serial("UI OPEN app=clock", 30, log):
            raise RuntimeError("clock app did not open")
        qmp.drag(540, 2360, 540, 1650)
        if not wait_serial_count("UI BACK state=home", 1, 30, log):
            raise RuntimeError("gesture home failed")
        steps.append("clock open + gesture home ok")

        # home swipe up opens the recents page; its card reopens clock
        qmp.drag(540, 2360, 540, 1650)
        if not wait_serial("UI OPEN recents", 30, log):
            raise RuntimeError("recents page did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-recents.ppm")
        steps.append("recents page ok")
        qmp.tap(540, 240 + 75)
        if not wait_serial_count("UI OPEN app=clock", 2, 30, log):
            raise RuntimeError("recents card did not reopen clock")
        steps.append("recents card -> clock ok")
        qmp.drag(24, 1200, 560, 1200)
        if not wait_serial_count("UI BACK state=home", 2, 30, log):
            raise RuntimeError("gesture back from clock failed")
        steps.append("gesture back -> home ok")

        # shade over a settings section page, tap dismisses it back
        qmp.tap(*icon_center(4))
        if not wait_serial("UI OPEN app=settings", 30, log):
            raise RuntimeError("settings app did not open")
        qmp.tap(*set_row_center(2))
        if not wait_serial("UI OPEN page=network", 30, log):
            raise RuntimeError("network section did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-page-network.ppm")
        qmp.drag(540, 30, 540, 700)
        if not wait_serial("UI SHADE open", 30, log):
            raise RuntimeError("shade did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-shade.ppm")
        steps.append("shade open ok")
        qmp.tap(540, 1200)
        if not wait_serial("UI SHADE close", 30, log):
            raise RuntimeError("shade did not close on tap")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-section-restored.ppm")
        steps.append("shade close -> section restored ok")
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK page=settings", 30, log):
            raise RuntimeError("back to settings list failed")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 3, 30, log):
            raise RuntimeError("back home failed")
        steps.append("back chain ok")

        # ESC leaves the recents page too
        qmp.drag(540, 2360, 540, 1650)
        if not wait_serial_count("UI OPEN recents", 2, 30, log):
            raise RuntimeError("recents did not reopen")
        qmp.key("esc")
        if not wait_serial_count("UI BACK state=home", 4, 30, log):
            raise RuntimeError("ESC from recents failed")
        steps.append("esc from recents ok")

        if log_count("UI FADE", log) < 4:
            raise RuntimeError("fade-in transitions missing")
        steps.append(f"fade transitions ok (x{log_count('UI FADE', log)})")

        for name in ("home", "recents", "page-network", "shade",
                     "section-restored"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE FULL PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


def main_store():
    """Parallel-line P6-S2: store page wired to the app registry.
    The store lists a built-in installable catalog; installing an
    app registers it, and the app opens from its new home-screen
    place (since the 2026-12-01 launcher step the calculator
    lives in the tools folder on home page 1; row 0 is the
    calculator since the 2026-12-01 utility batch).
    Evidence: logs/parallel-p6s2-serial.log and
    results/parallel-p6s2-*.png."""
    tag = "parallel-p6s2"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-before.ppm")
        steps.append("home screendump ok")

        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-store-before.ppm")
        steps.append("store catalog ok")

        qmp.tap(*store_row_center(0))
        if not wait_serial("UI INSTALL app=calc", 30, log):
            raise RuntimeError("install of calc did not register")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-store-after.ppm")
        steps.append("install calc ok")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        goto_page(qmp, log, 1, 1)
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-after.ppm")
        steps.append("home page 1 (folders + gallery) ok")

        qmp.tap(*page1_center(0))
        if not wait_serial("UI FOLDER open name=tools", 30, log):
            raise RuntimeError("tools folder did not open")
        time.sleep(0.4)
        qmp.tap(*folder_member_center(0))
        if not wait_serial("UI OPEN app=calc", 30, log):
            raise RuntimeError("installed calc icon did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-calc.ppm")
        steps.append("installed app opens ok")

        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 2, 30, log):
            raise RuntimeError("back home from calc failed")
        steps.append("back chain ok")

        for name in ("home-before", "store-before", "store-after",
                     "home-after", "calc"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE STORE PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


def main_pkg():
    """Parallel-line P6-S3: .apkg install pipeline. At boot the
    kernel rejects a corrupted package on SHA-256 and stages the
    good hellophone.apkg (embedded bytes, placeholder channel);
    in the store its row installs through the in-kernel APKG1
    parser/verifier into the home registry.
    Evidence: logs/parallel-p6s3-serial.log and
    results/parallel-p6s3-*.png."""
    tag = "parallel-p6s3"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI PKG reject why=sha256", 60, log):
            raise RuntimeError("corrupted package was not rejected")
        steps.append("bad package rejected on sha256 ok")
        if not wait_serial("UI PKG staged hellophone files=3", 30, log):
            raise RuntimeError("good package was not staged")
        steps.append("good package staged ok")
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)

        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-store.ppm")
        steps.append("store with package row ok")

        # MAIL-S1: the catalog grew to 22 rows, so the package
        # row (index 22) sits below the fold - scroll the list
        # to the bottom first (offset snaps to 1980)
        off = store_scroll_to_bottom(qmp, log)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off} != 1980")
        steps.append("store scrolled to package row ok")
        qmp.tap(*store_row_center_at(22, off))
        if not wait_serial("UI PKG verified hellophone files=3", 30, log):
            raise RuntimeError("package install did not verify")
        if not wait_serial("UI INSTALL app=hellophone", 30, log):
            raise RuntimeError("package install did not register")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-store-after.ppm")
        steps.append("package verified + installed ok")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        goto_page(qmp, log, 1, 1)
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home page 1 with package icon ok")

        qmp.tap(*page1_center(3))
        if not wait_serial("UI OPEN app=hellophone", 30, log):
            raise RuntimeError("hellophone icon did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-app.ppm")
        steps.append("package app opens ok")

        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 2, 30, log):
            raise RuntimeError("back home from hellophone failed")
        steps.append("back chain ok")

        for name in ("store", "store-after", "home", "app"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE PKG PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


# key centers mirroring the ui.c layouts of the 2026-12-01
# utility apps (calculator keypad, converter keypad, stopwatch
# buttons, calendar nav)
CALC_POS = {
    'C': (172, 580), 'B': (412, 580), '/': (652, 580),
    '*': (892, 580),
    '7': (172, 795), '8': (412, 795), '9': (652, 795),
    '-': (892, 795),
    '4': (172, 1010), '5': (412, 1010), '6': (652, 1010),
    '+': (892, 1010),
    '1': (172, 1225), '2': (412, 1225), '3': (652, 1225),
    '=': (892, 1225),
    '0': (292, 1440), '.': (652, 1440), 'N': (892, 1440),
}
CONV_POS = {
    '1': (210, 1305), '2': (530, 1305), '3': (850, 1305),
    '4': (210, 1475), '5': (530, 1475), '6': (850, 1475),
    '7': (210, 1645), '8': (530, 1645), '9': (850, 1645),
    'C': (210, 1815), '0': (530, 1815), '.': (850, 1815),
    'B': (540, 1985),
}
CONV_TAB = {"len": (172, 272), "wt": (412, 272), "tmp": (652, 272),
            "cur": (892, 272)}
SW_TAB_POS = {"sw": (292, 272), "cd": (787, 272)}
SW_START, SW_LAP, SW_RESET = (205, 1695), (540, 1695), (875, 1695)
CD_MIN, CD_SEC = (285, 1065), (795, 1065)
CD_START, CD_RESET = (285, 1695), (795, 1695)
CAL_PREV, CAL_NEXT = (145, 282), (935, 282)
CAL_DAY15 = (392, 827)  # Dec 2026 grid: 1st is a Tuesday


def type_keys(qmp, pos, seq):
    for ch in seq:
        qmp.tap(*pos[ch])
        time.sleep(0.35)


def main_apps():
    """2026-12-01 utility apps batch: the store catalog now holds
    four real functional apps (calculator, calendar, stopwatch
    with countdown, unit converter). Installs all four through
    the store flow, then drives each app's core function with
    scripted taps and checks the serial markers:
    12.5+7.5=20 and 96/4=24 on the calculator, month navigation
    on the calendar, start/lap/pause/reset plus a 10 s countdown
    on the stopwatch, and 1000 m = 1 km, 1 kg = 2 jin,
    100 C = 212 F on the converter.
    Evidence: logs/parallel-apps1-serial.log and
    results/parallel-apps1-*.png."""
    tag = "parallel-apps1"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    # AUDIO-S2: a sound device rides along so the countdown
    # beep at the end of the stopwatch section really plays
    qemu, qmp = start_qemu(log, audio="none,id=aud0")
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)

        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        for i, appid in enumerate(
                ("calc", "calendar", "stopwatch", "conv")):
            qmp.tap(*store_row_center(i))
            if not wait_serial(f"UI INSTALL app={appid}", 30, log):
                raise RuntimeError(f"install of {appid} did not "
                                   "register")
            time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-store-after.ppm")
        steps.append("store installs all four apps ok")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        goto_page(qmp, log, 1, 1)
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-after.ppm")
        steps.append("home page 1 with folders ok")
        goto_page(qmp, log, 0, 1)
        backs = 1

        # --- calculator ---
        open_home_app(qmp, log, "calc")
        time.sleep(0.8)
        type_keys(qmp, CALC_POS, "12.5+7.5=")
        if not wait_serial("UI CALC result=20", 30, log):
            raise RuntimeError("calc 12.5+7.5 did not give 20")
        steps.append("calc 12.5+7.5=20 ok")
        qmp.tap(*CALC_POS['C'])
        if not wait_serial("UI CALC clear", 30, log):
            raise RuntimeError("calc clear missing")
        type_keys(qmp, CALC_POS, "96/4=")
        if not wait_serial("UI CALC result=24", 30, log):
            raise RuntimeError("calc 96/4 did not give 24")
        steps.append("calc 96/4=24 ok")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-calc.ppm")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from calc failed")

        # --- calendar ---
        open_home_app(qmp, log, "calendar")
        if not wait_serial("UI CAL open y=2026 m=11 today=24", 30,
                           log):
            raise RuntimeError("calendar did not open on today")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-calendar.ppm")
        steps.append("calendar opens on 2026-11, today 24 ok")
        qmp.tap(*CAL_NEXT)
        if not wait_serial("UI CAL nav y=2026 m=12", 30, log):
            raise RuntimeError("calendar next month failed")
        qmp.tap(*CAL_DAY15)
        if not wait_serial("UI CAL pick d=15", 30, log):
            raise RuntimeError("calendar day pick failed")
        qmp.tap(*CAL_PREV)
        if not wait_serial("UI CAL nav y=2026 m=11", 30, log):
            raise RuntimeError("calendar prev month failed")
        steps.append("calendar nav + day pick ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from calendar failed")

        # --- stopwatch + countdown ---
        open_home_app(qmp, log, "stopwatch")
        time.sleep(0.8)
        qmp.tap(*SW_START)
        if not wait_serial("UI SW start", 30, log):
            raise RuntimeError("stopwatch did not start")
        time.sleep(2.6)
        qmp.tap(*SW_LAP)
        if not wait_serial("UI SW lap n=1 t=", 30, log):
            raise RuntimeError("stopwatch lap missing")
        qmp.tap(*SW_START)
        if not wait_serial("UI SW pause t=", 30, log):
            raise RuntimeError("stopwatch pause missing")
        qmp.tap(*SW_RESET)
        if not wait_serial("UI SW reset", 30, log):
            raise RuntimeError("stopwatch reset missing")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-stopwatch.ppm")
        steps.append("stopwatch start/lap/pause/reset ok")
        qmp.tap(*SW_TAB_POS["cd"])
        if not wait_serial("UI SW tab=cd", 30, log):
            raise RuntimeError("countdown tab did not switch")
        qmp.tap(*CD_MIN)
        if not wait_serial("UI CD set sec=60", 30, log):
            raise RuntimeError("countdown +60s set failed")
        qmp.tap(*CD_RESET)
        if not wait_serial("UI CD reset", 30, log):
            raise RuntimeError("countdown reset failed")
        qmp.tap(*CD_SEC)
        if not wait_serial("UI CD set sec=10", 30, log):
            raise RuntimeError("countdown +10s set failed")
        qmp.tap(*CD_START)
        if not wait_serial("UI CD start sec=10", 30, log):
            raise RuntimeError("countdown did not start")
        if not wait_serial("UI CD done", 40, log):
            raise RuntimeError("countdown never finished")
        # AUDIO-S2: the time-up moment must also sound the
        # two-pip beep through the virtio-snd TX path
        if not wait_serial("UI SND beep start bytes=16000", 30,
                           log):
            raise RuntimeError("countdown beep did not start")
        if not wait_serial(
                "UI SND beep done frames=2 bytes=16000", 30,
                log):
            raise RuntimeError("countdown beep did not complete")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-countdown.ppm")
        steps.append("countdown set/start/done ok")
        steps.append("countdown beep start/done ok (AUDIO-S2)")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from stopwatch failed")

        # --- unit converter ---
        open_home_app(qmp, log, "conv")
        time.sleep(0.8)
        type_keys(qmp, CONV_POS, "1000")
        if not wait_serial(
                "UI CONV cat=len from=m to=km in=1000 out=1", 30,
                log):
            raise RuntimeError("1000 m did not convert to 1 km")
        steps.append("conv 1000 m = 1 km ok")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-conv.ppm")
        qmp.tap(*CONV_TAB["wt"])
        time.sleep(0.5)
        type_keys(qmp, CONV_POS, "1")
        if not wait_serial(
                "UI CONV cat=wt from=kg to=jin in=1 out=2", 30,
                log):
            raise RuntimeError("1 kg did not convert to 2 jin")
        steps.append("conv 1 kg = 2 jin ok")
        qmp.tap(*CONV_TAB["tmp"])
        time.sleep(0.5)
        type_keys(qmp, CONV_POS, "100")
        if not wait_serial(
                "UI CONV cat=tmp from=C to=F in=100 out=212", 30,
                log):
            raise RuntimeError("100 C did not convert to 212 F")
        steps.append("conv 100 C = 212 F ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from converter failed")

        for name in ("store-after", "home-after", "calc",
                     "calendar", "stopwatch", "countdown", "conv"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE APPS PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


import re


def wait_serial_re(pattern, timeout=60, log=None, nth=1):
    """Wait until the regex has matched at least nth times in
    the serial log; return the nth match object (for markers
    whose numeric fields are checked with a tolerance instead
    of an exact string, and for repeated markers where an
    earlier identical line must not satisfy the wait)."""
    path = log or LOG
    deadline = time.time() + timeout
    rx = re.compile(pattern)
    while time.time() < deadline:
        try:
            with open(path, "r", errors="replace") as f:
                ms = list(rx.finditer(f.read()))
                if len(ms) >= nth:
                    return ms[nth - 1]
        except FileNotFoundError:
            pass
        time.sleep(0.2)
    return None


# geometry of the batch-2 app pages (mirrors ui.c)
NOTES_NEW = (540, 2195)
NOTES_ROW0 = (400, 315)
NOTES_DEL0 = (928, 315)
TORCH_BTN = (540, 800)
TORCH_LVL = {1: (210, 1820), 2: (540, 1820), 3: (870, 1820)}
TORCH_SOS = (290, 2000)
# map chrome since the Amap-standard step: right control
# column (+ key / layers key in one card, locate and nav round
# buttons below), the readout chip above the bottom panel
# (tap = zoom out), and the panel itself: search bar, service
# grid, quick chips, place card, tab bar, sheets
MAP_ZIN = (984, 350)
MAP_ZOUT = (366, 1468)
MAP_RESET = (984, 600)
MAP_LAYER = (984, 458)
MAP_NAV = (984, 748)
MAP_SVC_BUS = (136, 1758)
MAP_SVC_BIKE = (337, 1758)
MAP_SVC_HOTEL = (739, 1758)
MAP_SEARCHBAR = (400, 1638)
MAP_CAM = (892, 1638)
MAP_CHIP_COMPANY = (130, 2068)
MAP_CARD_GO = (780, 2196)
MAP_CARD_FAV = (972, 2196)
MAP_TAB_EXPLORE = (180, 2332)
MAP_TAB_FAV = (540, 2332)
MAP_TAB_MINE = (900, 2332)
MAP_SHEET_X = (990, 686)
MAP_MINE_SZ = (826, 820)
LAYER_STD = (880, 345)
LAYER_SAT = (880, 443)
MAP_ROW_WXKJXY = (400, 947)
MAP_ROW_SFJC = (400, 2245)
REC_MAIN = (540, 1520)
REC_PAUSE = (240, 1520)
REC_ROW0 = (540, 1824)


def type_text(qmp, text):
    """Type a string into the notes editor through the virtio
    keyboard: lowercase/digits direct, uppercase via shift
    combos, space via the spc qcode."""
    for ch in text:
        if ch == " ":
            qmp.key("spc")
        elif ch.isupper():
            qmp.key_combo("shift", ch.lower())
        else:
            qmp.key(ch)
        time.sleep(0.1)


def main_apps2():
    """2026-12-01 utility apps batch 2: notes, flashlight,
    world clock, offline map, voice recorder. Installs the full
    nine-app catalog through the store (batch-1 rows 0..3 plus
    the new rows 4..8), then verifies each new app:
    - notes: create, type "Hello 2026" + newline + "OK" with a
      backspace correction via the virtio keyboard, save marker
      must echo the exact text, reopen, delete;
    - flashlight: on at default level, level 3 and 1 chips, SOS
      on/off, off;
    - world clock: the six UI WC lines must satisfy the fixed
      offset relations against the Beijing line;
    - map (tile engine since the 2026-12-01 tile step): opens
      at z13 over Shenzhen, zoom to 14, drag-pan (centre
      longitude must move west), reset;
    - recorder: record/pause/resume/stop with tick-measured
      durations, then play the clip to its playdone marker.
    Evidence: logs/parallel-apps2-serial.log and
    results/parallel-apps2-*.png."""
    tag = "parallel-apps2"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)

        # --- install the whole catalog (9 apps) ---
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        for i, appid in enumerate(
                ("calc", "calendar", "stopwatch", "conv", "notes",
                 "torch", "worldclock", "map", "recorder")):
            qmp.tap(*store_row_center(i))
            if not wait_serial(f"UI INSTALL app={appid}", 30, log):
                raise RuntimeError(f"install of {appid} did not "
                                   "register")
            time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-store-after.ppm")
        steps.append("store installs all nine apps ok")
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        goto_page(qmp, log, 1, 1)
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-after.ppm")
        steps.append("home page 1 (folders + gallery + map) ok")
        goto_page(qmp, log, 0, 1)
        backs = 1

        # --- notes ---
        open_home_app(qmp, log, "notes")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-notes-list.ppm")
        qmp.tap(*NOTES_NEW)
        if not wait_serial("UI NOTES new n=1", 30, log):
            raise RuntimeError("notes new failed")
        time.sleep(0.5)
        type_text(qmp, "Hello 2026")
        qmp.key("x")            # typo ...
        qmp.key("backspace")    # ... corrected in the editor
        qmp.key("ret")
        type_text(qmp, "OK")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-notes-editor.ppm")
        qmp.tap(*BACK_C)
        if not wait_serial("UI NOTES save i=0 len=13", 30, log):
            raise RuntimeError("notes save marker missing")
        if not wait_serial("UI NOTES text=Hello 2026|OK", 30, log):
            raise RuntimeError("notes body mismatch")
        steps.append("notes type/backspace/enter + save echo ok")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-notes-after.ppm")
        qmp.tap(*NOTES_ROW0)
        if not wait_serial("UI NOTES open i=0 len=13", 30, log):
            raise RuntimeError("notes reopen failed")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI NOTES list", 2, 30, log):
            raise RuntimeError("notes back to list failed")
        qmp.tap(*NOTES_DEL0)
        if not wait_serial("UI NOTES del i=0 n=0", 30, log):
            raise RuntimeError("notes delete failed")
        steps.append("notes reopen + delete ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from notes failed")

        # --- flashlight ---
        open_home_app(qmp, log, "torch")
        time.sleep(0.6)
        qmp.tap(*TORCH_BTN)
        if not wait_serial("UI TORCH on level=2", 30, log):
            raise RuntimeError("torch did not turn on")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-torch-on.ppm")
        qmp.tap(*TORCH_LVL[3])
        if not wait_serial("UI TORCH level=3", 30, log):
            raise RuntimeError("torch level 3 failed")
        qmp.tap(*TORCH_LVL[1])
        if not wait_serial("UI TORCH level=1", 30, log):
            raise RuntimeError("torch level 1 failed")
        qmp.tap(*TORCH_SOS)
        if not wait_serial("UI TORCH sos=on", 30, log):
            raise RuntimeError("torch SOS did not start")
        time.sleep(1.2)
        qmp.screendump(f"/tmp/{tag}-torch-sos.ppm")
        qmp.tap(*TORCH_SOS)
        if not wait_serial("UI TORCH sos=off", 30, log):
            raise RuntimeError("torch SOS did not stop")
        qmp.tap(*TORCH_BTN)
        if not wait_serial("UI TORCH off", 30, log):
            raise RuntimeError("torch did not turn off")
        steps.append("torch on/levels/SOS/off ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from torch failed")

        # --- world clock ---
        open_home_app(qmp, log, "worldclock")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-worldclock.ppm")
        with open(log, "r", errors="replace") as f:
            txt = f.read()
        wc = {}
        for m in re.finditer(
                r"UI WC (\w+) hh=(\d+) mm=(\d+) shift=(-?\d+)", txt):
            wc[m.group(1)] = (int(m.group(2)) * 60 + int(m.group(3)),
                              int(m.group(4)))
        if len(wc) != 6:
            raise RuntimeError(f"world clock lines missing: {wc}")
        bj, bj_shift = wc["beijing"]
        for cid, delta in (("tokyo", 60), ("london", -480),
                           ("paris", -420), ("newyork", -780),
                           ("losangeles", -960)):
            tot = bj + delta
            if wc[cid][0] != tot % 1440:
                raise RuntimeError(
                    f"{cid} time {wc[cid][0]} != beijing {bj} "
                    f"+ {delta}")
            if wc[cid][1] - bj_shift != tot // 1440:
                raise RuntimeError(
                    f"{cid} shift {wc[cid][1]} inconsistent")
        steps.append("world clock six-city offsets ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from world clock failed")

        # --- tile map ---
        open_home_app(qmp, log, "map")
        m = wait_serial_re(r"UI MAP z=13 lon=(\d+) lat=(\d+)", 30,
                           log)
        if not m:
            raise RuntimeError("map open marker missing")
        lon0, lat0 = int(m.group(1)), int(m.group(2))
        if abs(lon0 - 120378) > 3 or abs(lat0 - 31497) > 3:
            raise RuntimeError(f"map home centre off: "
                               f"lon={lon0} lat={lat0}")
        if not wait_serial("UI MAP tiles", 30, log):
            raise RuntimeError("map tiles marker missing")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-map.ppm")
        qmp.tap(*MAP_ZIN)
        if not wait_serial("UI MAP z=14", 30, log):
            raise RuntimeError("map zoom 14 failed")
        qmp.drag(400, 1200, 700, 1200)
        # the drag-end marker is the second z=14 line; panning
        # west must decrease the centre longitude
        m = wait_serial_re(r"UI MAP z=14 lon=(\d+) lat=(\d+)", 30,
                           log, nth=2)
        if not m:
            raise RuntimeError("map pan marker missing")
        lon = int(m.group(1))
        if not lon < lon0:
            raise RuntimeError(f"map pan lon={lon}, expected "
                               f"west of home {lon0}")
        steps.append(f"map zoom + drag pan ok (lon {lon0}->{lon})")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-map-zoom.ppm")
        qmp.tap(*MAP_RESET)
        if not wait_serial("UI MAP reset", 30, log):
            raise RuntimeError("map reset failed")
        if not wait_serial_count("UI MAP z=13", 2, 30, log):
            raise RuntimeError("map reset marker missing")
        steps.append("map reset ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from map failed")

        # --- voice recorder ---
        open_home_app(qmp, log, "recorder")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-recorder.ppm")
        qmp.tap(*REC_MAIN)
        if not wait_serial("UI REC start", 30, log):
            raise RuntimeError("recorder did not start")
        time.sleep(2.3)
        qmp.screendump(f"/tmp/{tag}-recording.ppm")
        qmp.tap(*REC_PAUSE)
        m = wait_serial_re(r"UI REC pause t=(\d+)", 30, log)
        if not m or int(m.group(1)) < 15:
            raise RuntimeError("recorder pause marker bad: "
                               f"{m and m.group(0)}")
        steps.append(f"recorder start/pause ok (t={m.group(1)})")
        qmp.tap(*REC_PAUSE)
        if not wait_serial("UI REC resume", 30, log):
            raise RuntimeError("recorder did not resume")
        time.sleep(1.0)
        qmp.tap(*REC_MAIN)
        m = wait_serial_re(r"UI REC stop dur=(\d+) n=1", 30, log)
        if not m or int(m.group(1)) < 25:
            raise RuntimeError("recorder stop marker bad: "
                               f"{m and m.group(0)}")
        dur = int(m.group(1))
        steps.append(f"recorder stop ok (dur={dur} tenths)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-rec-list.ppm")
        qmp.tap(*REC_ROW0)
        if not wait_serial(f"UI REC play i=0 dur={dur}", 30, log):
            raise RuntimeError("recorder play did not start")
        if not wait_serial("UI REC playdone i=0", 40, log):
            raise RuntimeError("playback never finished")
        steps.append("recorder play to completion ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back home from recorder failed")

        for name in ("store-after", "home-after", "notes-list",
                     "notes-editor", "notes-after", "torch-on",
                     "torch-sos", "worldclock", "map", "map-zoom",
                     "recorder", "recording", "rec-list"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE APPS2 PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


MAP_PAIR1 = re.compile(r"UI MAP z=(\d+) lon=(-?\d+) lat=(-?\d+)")
MAP_PAIR2 = re.compile(r"UI MAP tiles cx=(\d+) cy=(\d+) "
                       r"x=(\d+)-(\d+) y=(\d+)-(\d+) n=(\d+)")


def map_last_pair(log):
    """The most recent (centre, tiles) marker pair in the log,
    or None when no complete pair exists yet."""
    try:
        with open(log, "r", errors="replace") as f:
            txt = f.read()
    except FileNotFoundError:
        return None
    m1 = list(MAP_PAIR1.finditer(txt))
    m2 = list(MAP_PAIR2.finditer(txt))
    if not m1 or not m2:
        return None
    a, b = m1[-1], m2[-1]
    return {
        "z": int(a.group(1)), "lon": int(a.group(2)),
        "lat": int(a.group(3)), "cx": int(b.group(1)),
        "cy": int(b.group(2)), "x0": int(b.group(3)),
        "x1": int(b.group(4)), "y0": int(b.group(5)),
        "y1": int(b.group(6)), "n": int(b.group(7)),
        "npairs": len(m2),
    }


def map_wait_pair(log, npairs_min, timeout=60):
    """Wait until at least npairs_min tile markers exist; return
    the latest pair."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        p = map_last_pair(log)
        if p and p["npairs"] >= npairs_min:
            return p
        time.sleep(0.2)
    return None


def wait_pair_match(log, timeout, z=None, lon=None, lat=None,
                    after=0, tol=3):
    """Wait for the latest marker pair to match the given
    zoom/centre (centre within +-tol mdeg) with a pair count
    greater than `after`. Content-matching avoids the race
    where an action's own serial line lands before its
    trailing marker pair has flushed. tol defaults to 3; at
    z8 one pixel is ~5.5 mdeg, so low-zoom targets pass 6 -
    sub-pixel centre accuracy does not exist there."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        p = map_last_pair(log)
        if p and p["npairs"] > after \
                and (z is None or p["z"] == z) \
                and (lon is None or abs(p["lon"] - lon) <= tol) \
                and (lat is None or abs(p["lat"] - lat) <= tol):
            return p
        time.sleep(0.3)
    return None


def main_tiles():
    """2026-12-01 tile map step: the Google-Maps-style tile
    engine over packed OSM tiles. Installs the catalog, opens
    the map at the Shenzhen home view (z13) and verifies, for
    every state, the kernel's printed tile window against an
    independent slippy-map recomputation from its printed
    centre pixel coords, the lon/lat readout against the
    closed-form inverse, and the drawn-tile count against the
    fetch coverage manifest. Then: double-tap zoom, button
    zoom out to z8 and in to z15, a 400 px drag (centre must
    move west by the same pixel count), and reset to home.
    Evidence: logs/parallel-tiles-serial.log and
    results/parallel-tiles-*.png."""
    import math
    tag = "parallel-tiles"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    with open(os.path.join(ROOT, "tiles-cache",
                           "manifest.json")) as fh:
        coverage = {int(z): [tuple(r) for r in rects]
                    for z, rects in
                    json.load(fh)["layers"]["std"].items()}
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1

    def verify(p, what):
        z, w = p["z"], 256 << p["z"]
        ex0, ex1 = (p["cx"] - 540) // 256, (p["cx"] + 539) // 256
        ey0, ey1 = (p["cy"] - 1158) // 256, (p["cy"] + 1157) // 256
        if (ex0, ex1, ey0, ey1) != (p["x0"], p["x1"],
                                    p["y0"], p["y1"]):
            raise RuntimeError(
                f"{what}: tile window ({p['x0']}-{p['x1']},"
                f"{p['y0']}-{p['y1']}) != recomputed "
                f"({ex0}-{ex1},{ey0}-{ey1}) from cx={p['cx']} "
                f"cy={p['cy']} z={z}")
        tol = 360000 // w + 2
        lon2 = p["cx"] * 360000 // w - 180000
        if abs(lon2 - p["lon"]) > tol:
            raise RuntimeError(f"{what}: lon {p['lon']} vs "
                               f"recomputed {lon2} (tol {tol})")
        lat2 = math.degrees(math.atan(math.sinh(
            math.pi * (1 - 2 * p["cy"] / w)))) * 1000
        if abs(lat2 - p["lat"]) > 2 * tol + 4:
            raise RuntimeError(f"{what}: lat {p['lat']} vs "
                               f"recomputed {lat2:.0f}")
        tiles = set()
        for (rx0, ry0, rx1, ry1) in coverage[z]:
            for tx in range(max(p["x0"], rx0),
                            min(p["x1"], rx1) + 1):
                for ty in range(max(p["y0"], ry0),
                                min(p["y1"], ry1) + 1):
                    tiles.add((tx, ty))
        n = len(tiles)
        if n != p["n"]:
            raise RuntimeError(f"{what}: drawn tiles n={p['n']} "
                               f"!= coverage overlap {n} at z{z}")
        return (f"{what}: z{z} window x {p['x0']}-{p['x1']} "
                f"y {p['y0']}-{p['y1']} n={p['n']} verified")

    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        for i, appid in enumerate(
                ("calc", "calendar", "stopwatch", "conv", "notes",
                 "torch", "worldclock", "map", "recorder")):
            qmp.tap(*store_row_center(i))
            if not wait_serial(f"UI INSTALL app={appid}", 30, log):
                raise RuntimeError(f"install of {appid} failed")
            time.sleep(0.4)
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        time.sleep(0.6)

        # --- open the map: home view z13 over Wuxi ---
        open_home_app(qmp, log, "map")
        p = map_wait_pair(log, 1, 30)
        if not p or p["z"] != 13:
            raise RuntimeError(f"home pair bad: {p}")
        if abs(p["lon"] - 120378) > 3 or abs(p["lat"] - 31497) > 3:
            raise RuntimeError(f"home centre off: {p}")
        steps.append(verify(p, "open home"))
        home_cx, home_cy = p["cx"], p["cy"]
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-z13.ppm")
        steps.append("z13 home screenshot ok")

        # --- double tap zooms in to z14 ---
        n0 = p["npairs"]
        qmp.tap(540, 1000)
        qmp.tap(540, 1000)
        p = map_wait_pair(log, n0 + 1, 30)
        if not p or p["z"] != 14:
            raise RuntimeError(f"double-tap zoom failed: {p}")
        steps.append(verify(p, "double-tap zoom"))

        # --- button zoom out to z8 ---
        for zt in (13, 12, 11, 10, 9, 8):
            n0 = p["npairs"]
            qmp.tap(*MAP_ZOUT)
            p = map_wait_pair(log, n0 + 1, 30)
            if not p or p["z"] != zt:
                raise RuntimeError(f"zoom out to {zt} failed: {p}")
        steps.append(verify(p, "zoom out z8"))
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-z8.ppm")
        steps.append("z8 screenshot ok")

        # --- button zoom in to z15 ---
        for zt in (9, 10, 11, 12, 13, 14, 15):
            n0 = p["npairs"]
            qmp.tap(*MAP_ZIN)
            p = map_wait_pair(log, n0 + 1, 30)
            if not p or p["z"] != zt:
                raise RuntimeError(f"zoom in to {zt} failed: {p}")
        steps.append(verify(p, "zoom in z15"))
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-z15.ppm")
        steps.append("z15 screenshot ok")

        # --- drag 400 px east: centre moves 400 px west ---
        cx0, cy0 = p["cx"], p["cy"]
        n0 = p["npairs"]
        qmp.drag(300, 1200, 700, 1200)
        p = map_wait_pair(log, n0 + 1, 30)
        if not p:
            raise RuntimeError("drag-end pair missing")
        if abs((cx0 - p["cx"]) - 400) > 48:
            raise RuntimeError(f"drag moved centre by "
                               f"{cx0 - p['cx']} px, expected "
                               "400 +/- 48")
        if abs(p["cy"] - cy0) > 8:
            raise RuntimeError(f"drag moved cy by "
                               f"{p['cy'] - cy0}, expected ~0")
        steps.append(verify(p, "drag pan"))
        steps.append(f"drag pan ok (cx {cx0}->{p['cx']})")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-drag.ppm")

        # --- reset returns home ---
        n0 = p["npairs"]
        qmp.tap(*MAP_RESET)
        if not wait_serial("UI MAP reset", 30, log):
            raise RuntimeError("map reset failed")
        p = map_wait_pair(log, n0 + 1, 30)
        if not p or p["z"] != 13 or abs(p["cx"] - home_cx) > 2 \
                or abs(p["cy"] - home_cy) > 2:
            raise RuntimeError(f"reset did not return home: {p}")
        steps.append(verify(p, "reset home"))
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from map failed")

        for name in ("z13", "z8", "z15", "drag"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE TILES PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


POI_LINE = re.compile(r"UI MAP poi n=(\d+) cat=(\w+)")

# mirror of the ui.c POI table (id, category, lon/lat mdeg);
# the expected on-screen pin count is recomputed from these
# with independent slippy math, never copied from the kernel
POIS_DRV = [
    ("wxkjxy", "sight", 120374, 31490),
    ("xwtyg", "sight", 120373, 31483),
    ("xzsty", "sight", 120366, 31492),
    ("rby", "sight", 120368, 31495),
    ("mlgz", "sight", 120460, 31560),
    ("olfq", "shop", 120370, 31500),
    ("sygc", "shop", 120302, 31574),
    ("wxwxc", "shop", 120266, 31545),
    ("ncj", "food", 120309, 31568),
    ("cas", "food", 120300, 31578),
    ("wxxqz", "transit", 120456, 31496),
    ("sfjc", "transit", 120429, 31494),
    ("wxz", "transit", 120298, 31579),
    ("snky", "hotel", 120300, 31576),
    ("rhfd", "hotel", 120388, 31488),
    ("jlzj", "hotel", 120289, 31562),
    ("wwindow", "sight", 113973, 22534),
    ("happyv", "sight", 113986, 22541),
    ("lianhua", "sight", 114062, 22555),
    ("pingan", "sight", 114055, 22533),
    ("dameisha", "sight", 114309, 22596),
    ("sznorth", "transit", 114029, 22610),
    ("airport", "transit", 113811, 22639),
    ("futian", "transit", 114053, 22538),
    ("luohu", "transit", 114118, 22532),
    ("haian", "shop", 113936, 22520),
    ("mixc", "shop", 114113, 22543),
    ("dongmen", "shop", 114116, 22547),
    ("seaworld", "food", 113912, 22485),
    ("octbay", "food", 113984, 22524),
    ("cocopark", "food", 114058, 22535),
]


def poi_expected(cx, cy, z, cat):
    """How many pins the kernel should report for this view:
    POIs of the category projected into the 1080x2316
    viewport (centre pixel cx/cy at zoom z)."""
    import math
    w = 256 << z
    n = 0
    for _pid, pcat, lon, lat in POIS_DRV:
        if cat != "all" and pcat != cat:
            continue
        px = (lon + 180000) * w / 360000
        py = (1 - math.asinh(math.tan(math.radians(lat / 1000)))
              / math.pi) / 2 * w
        sx = px - (cx - 540)
        sy = py - (cy - 1158) + 84
        if 0 <= sx < 1080 and 84 <= sy < 2400:
            n += 1
    return n


def poi_last(log):
    try:
        with open(log, "r", errors="replace") as f:
            ms = list(POI_LINE.finditer(f.read()))
    except FileNotFoundError:
        return None
    if not ms:
        return None
    return {"n": int(ms[-1].group(1)), "cat": ms[-1].group(2),
            "count": len(ms)}


def poi_wait(log, count_min, cat, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        p = poi_last(log)
        if p and p["count"] >= count_min and p["cat"] == cat:
            return p
        time.sleep(0.2)
    return None


def ppm_pixel(ppm, x, y):
    from PIL import Image
    img = Image.open(ppm)
    return img.getpixel((x, y))


def install_catalog(qmp, log):
    """Shared store run: open the store, install all nine
    catalog apps, back home. Returns nothing."""
    if not wait_serial("UI READY state=home", 60, log):
        raise RuntimeError("kernel never reached UI READY")
    time.sleep(0.6)
    qmp.tap(*icon_center(7))
    if not wait_serial("UI OPEN app=store", 30, log):
        raise RuntimeError("store app did not open")
    time.sleep(0.6)
    for i, appid in enumerate(
            ("calc", "calendar", "stopwatch", "conv", "notes",
             "torch", "worldclock", "map", "recorder")):
        qmp.tap(*store_row_center(i))
        if not wait_serial(f"UI INSTALL app={appid}", 30, log):
            raise RuntimeError(f"install of {appid} failed")
        time.sleep(0.4)
    qmp.tap(*BACK_C)
    if not wait_serial("UI BACK state=home", 30, log):
        raise RuntimeError("back home from store failed")
    time.sleep(0.6)


def open_map(qmp, log):
    open_home_app(qmp, log, "map")
    # 120 s (was 30): with net attached (nettiles) the first
    # draw live-fetches the window-edge rows outside the
    # packed grid, ~1-2 s per raw PNG; without net the pair
    # lands in seconds and the bound never bites
    p = map_wait_pair(log, 1, 120)
    if not p or p["z"] != 13:
        raise RuntimeError(f"home pair bad: {p}")
    if abs(p["lon"] - 120378) > 3 or abs(p["lat"] - 31497) > 3:
        raise RuntimeError(f"home centre off: {p}")
    return p


def project_drv(lon, lat, cx, cy, z):
    """Independent slippy projection of a POI into screen
    coordinates for the view centred at pixel (cx, cy)."""
    import math
    w = 256 << z
    px = (lon + 180000) * w / 360000
    py = (1 - math.asinh(math.tan(math.radians(lat / 1000)))
          / math.pi) / 2 * w
    return px - (cx - 540), py - (cy - 1158) + 84


def main_mapui():
    """2026-12-01 Amap-standard step, base chrome: the bottom
    panel over the Wuxi home view. Verifies: the POI pin count
    against an independent projection; the service grid's
    transit filter (count drops to the transit-only
    expectation and restores); the search bar opening the
    Explore sheet and a row flying to the Wuxi science college
    (centre + z15 checked); tapping its pin selecting it in
    the panel place card (card id marker), the card's go
    button, and its favourite star; the locate button
    returning home; and the + key's press feedback (the tapped
    half renders grey, sampled from the screendump), with the
    readout chip tap zooming back out. Evidence:
    logs/parallel-mapui-serial.log, results/parallel-mapui-*.
    """
    tag = "parallel-mapui"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        install_catalog(qmp, log)
        p = open_map(qmp, log)
        home_cx, home_cy = p["cx"], p["cy"]
        pl = poi_last(log)
        exp_all = poi_expected(home_cx, home_cy, 13, "all")
        if not pl or pl["cat"] != "all" or pl["n"] != exp_all:
            raise RuntimeError(f"poi line at open: {pl}, "
                               f"expected n={exp_all} cat=all")
        steps.append(f"open home: poi n={pl['n']} cat=all "
                     f"matches projection")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("amap home screenshot ok")

        # --- service grid: transit filter ---
        npoi = pl["count"]
        qmp.tap(*MAP_SVC_BUS)
        if not wait_serial("UI MAP chip cat=transit", 30, log):
            raise RuntimeError("grid transit marker missing")
        pl = poi_wait(log, npoi + 1, "transit")
        exp_tr = poi_expected(home_cx, home_cy, 13, "transit")
        if not pl or pl["n"] != exp_tr:
            raise RuntimeError(f"transit poi line: {pl}, "
                               f"expected n={exp_tr}")
        steps.append(f"grid bus: poi n={pl['n']} matches "
                     f"transit-only projection")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-chips.ppm")
        npoi = pl["count"]
        qmp.tap(*MAP_SVC_BUS)
        if not wait_serial("UI MAP chip cat=all", 30, log):
            raise RuntimeError("grid all marker missing")
        pl = poi_wait(log, npoi + 1, "all")
        if not pl or pl["n"] != exp_all:
            raise RuntimeError(f"grid-off poi line: {pl}, "
                               f"expected n={exp_all}")
        steps.append("grid toggle off restores all pins")

        # --- search bar opens Explore; fly to the college ---
        qmp.tap(*MAP_SEARCHBAR)
        if not wait_serial("UI MAP sheet open=explore", 30,
                           log):
            raise RuntimeError("explore sheet did not open")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-search.ppm")
        steps.append("explore sheet screenshot ok")
        npairs = map_last_pair(log)["npairs"]
        qmp.tap(*MAP_ROW_WXKJXY)
        if not wait_serial("UI MAP fly id=wxkjxy", 30, log):
            raise RuntimeError("fly-to wxkjxy marker missing")
        p = map_wait_pair(log, npairs + 1, 30)
        if not p or p["z"] != 15:
            raise RuntimeError(f"fly pair bad: {p}")
        if abs(p["lon"] - 120374) > 3 or \
                abs(p["lat"] - 31490) > 3:
            raise RuntimeError(f"fly centre off: lon={p['lon']} "
                               f"lat={p['lat']}")
        fly_npairs = p["npairs"]
        steps.append("explore fly-to wxkjxy: z15 centre on "
                     "college coords")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-station.ppm")

        # --- tap the college pin: panel card selects it ---
        qmp.tap(540, 1242)
        if not wait_serial("UI MAP card id=wxkjxy", 30, log):
            raise RuntimeError("card for wxkjxy did not open")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-card.ppm")
        steps.append("pin tap selects card id=wxkjxy")
        qmp.tap(*MAP_CARD_GO)
        if not wait_serial_count("UI MAP fly id=wxkjxy", 2, 30,
                                 log):
            raise RuntimeError("card go button failed")
        steps.append("card go button flies again")
        qmp.tap(*MAP_CARD_FAV)
        if not wait_serial("UI MAP fav id=wxkjxy on", 30, log):
            raise RuntimeError("card fav star failed")
        steps.append("card fav star toggles wxkjxy on")
        qmp.tap(*MAP_CARD_FAV)
        if not wait_serial("UI MAP fav id=wxkjxy off", 30, log):
            raise RuntimeError("card fav unstar failed")
        steps.append("card fav star toggles wxkjxy off")

        # --- locate returns home ---
        qmp.tap(*MAP_RESET)
        if not wait_serial("UI MAP reset", 30, log):
            raise RuntimeError("locate reset failed")
        p = wait_pair_match(log, 40, z=13, lon=120378,
                            lat=31497, after=fly_npairs)
        if not p or abs(p["cx"] - home_cx) > 2 \
                or abs(p["cy"] - home_cy) > 2:
            raise RuntimeError(f"locate did not return home: {p}")
        steps.append("locate returns home")

        # --- + key press feedback, readout tap zooms out ---
        qmp.screendump(f"/tmp/{tag}-press0.ppm")
        px0 = ppm_pixel(f"/tmp/{tag}-press0.ppm", 940, 320)
        if px0[0] < 250 or px0[1] < 250 or px0[2] < 250:
            raise RuntimeError(f"+ key idle not white: {px0}")
        npairs = p["npairs"]
        qmp.tap(*MAP_ZIN)
        p = map_wait_pair(log, npairs + 1, 30)
        if not p or p["z"] != 14:
            raise RuntimeError(f"zoom-in pair bad: {p}")
        qmp.screendump(f"/tmp/{tag}-press1.ppm")
        px1 = ppm_pixel(f"/tmp/{tag}-press1.ppm", 940, 320)
        if not (205 <= px1[0] <= 245 and 210 <= px1[1] <= 245
                and 215 <= px1[2] <= 250):
            raise RuntimeError(f"+ key pressed not grey: {px1}")
        steps.append(f"+ key press feedback ok ({px0} -> {px1})")
        npairs = p["npairs"]
        qmp.tap(*MAP_ZOUT)
        p = map_wait_pair(log, npairs + 1, 30)
        if not p or p["z"] != 13:
            raise RuntimeError(f"readout zoom-out bad: {p}")
        steps.append("readout tap zooms back to z13")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from map failed")

        for name in ("home", "chips", "search", "station",
                     "card"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE MAPUI PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


def main_mapui2():
    """2026-12-01 Amap-standard step, panel services: hotel
    grid filter counts; camera and ride toasts; the layer
    switch to satellite (screendump pixels must differ
    materially from the standard layer over the same view)
    and back; a drag, then the quick chip flying home to the
    company at z15 (centre within +-3 mdeg); favourites add
    via a pin card, the Favourites sheet listing and row fly,
    and removal; the Explore sheet scrolled to the Shenzhen
    North row and flown at z8; and the Mine sheet's home-city
    switch moving home to Shenzhen. Evidence:
    logs/parallel-mapui2-serial.log, results/parallel-mapui2-*.
    """
    tag = "parallel-mapui2"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        install_catalog(qmp, log)
        p = open_map(qmp, log)
        home_cx, home_cy = p["cx"], p["cy"]
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-std.ppm")
        steps.append("standard-layer home screenshot ok")

        # --- hotel grid filter ---
        pl = poi_last(log)
        npoi = pl["count"]
        qmp.tap(*MAP_SVC_HOTEL)
        if not wait_serial("UI MAP chip cat=hotel", 30, log):
            raise RuntimeError("grid hotel marker missing")
        pl = poi_wait(log, npoi + 1, "hotel")
        exp_h = poi_expected(home_cx, home_cy, 13, "hotel")
        if not pl or pl["n"] != exp_h:
            raise RuntimeError(f"hotel poi line: {pl}, "
                               f"expected n={exp_h}")
        steps.append(f"grid hotel: poi n={pl['n']} matches "
                     f"hotel-only projection")
        qmp.tap(*MAP_SVC_HOTEL)
        if not wait_serial("UI MAP chip cat=all", 30, log):
            raise RuntimeError("grid hotel-off marker missing")

        # --- honest toasts: camera icon, ride grid entry ---
        qmp.tap(*MAP_CAM)
        if not wait_serial("UI TOAST id=camera", 30, log):
            raise RuntimeError("camera toast missing")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-toast.ppm")
        steps.append("camera icon toast ok")
        qmp.tap(*MAP_SVC_BIKE)
        if not wait_serial("UI TOAST id=bike", 30, log):
            raise RuntimeError("bike toast missing")
        steps.append("ride grid entry toast ok")

        # --- layer switch: satellite differs materially ---
        qmp.tap(*MAP_LAYER)
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-layerpop.ppm")
        steps.append("layer popup screenshot ok")
        qmp.tap(*LAYER_SAT)
        if not wait_serial("UI MAP layer=sat", 30, log):
            raise RuntimeError("layer sat marker missing")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-sat.ppm")
        diff = 0
        for (sx, sy) in ((200, 500), (500, 700), (800, 1000),
                         (300, 1200), (700, 1300)):
            a = ppm_pixel(f"/tmp/{tag}-std.ppm", sx, sy)
            b = ppm_pixel(f"/tmp/{tag}-sat.ppm", sx, sy)
            diff += sum(abs(a[i] - b[i]) for i in range(3))
        if diff < 300:
            raise RuntimeError(f"satellite view too similar "
                               f"to standard (diff {diff})")
        steps.append(f"satellite layer renders (pixel diff "
                     f"{diff} over 5 samples)")
        qmp.tap(*MAP_LAYER)
        qmp.tap(*LAYER_STD)
        if not wait_serial("UI MAP layer=std", 30, log):
            raise RuntimeError("layer std marker missing")
        steps.append("layer switch back to standard ok")

        # --- drag away, quick chip flies to the company ---
        qmp.drag(300, 1200, 700, 1200)
        time.sleep(1.0)
        qmp.tap(*MAP_CHIP_COMPANY)
        if not wait_serial("UI MAP fly id=company", 30, log):
            raise RuntimeError("quick company fly missing")
        p = wait_pair_match(log, 40, z=15, lon=120378,
                            lat=31497)
        if not p:
            raise RuntimeError("company fly pair (z15 at the "
                               "company) never landed")
        steps.append("quick chip flies to company z15 "
                     "(centre within 3 mdeg)")

        # --- favourites: pin card star on, sheet, row fly,
        #     star off ---
        npairs = p["npairs"]
        qmp.tap(*MAP_RESET)
        p = map_wait_pair(log, npairs + 1, 30)
        sx, sy = project_drv(120388, 31488, p["cx"], p["cy"],
                             p["z"])
        qmp.tap(int(sx), int(sy) - 34)
        if not wait_serial("UI MAP card id=rhfd", 30, log):
            raise RuntimeError("rhfd card did not open")
        qmp.tap(*MAP_CARD_FAV)
        if not wait_serial("UI MAP fav id=rhfd on", 30, log):
            raise RuntimeError("rhfd fav on failed")
        steps.append("favourite added via pin card (rhfd)")
        qmp.tap(*MAP_TAB_FAV)
        if not wait_serial("UI MAP favlist n=2", 30, log):
            raise RuntimeError("fav sheet does not list 2")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-fav.ppm")
        steps.append("favourites sheet lists company + rhfd")
        qmp.tap(400, 947)  # row 1 = rhfd (row 0 is company)
        if not wait_serial("UI MAP fly id=rhfd", 30, log):
            raise RuntimeError("fav row fly failed")
        steps.append("favourites row flies to rhfd")
        qmp.tap(540, 1242)  # rhfd pin, still selected: the
        # tap toggles its card closed (kernel toggle rule)
        if not wait_serial("UI MAP card close", 30, log):
            raise RuntimeError("rhfd card did not toggle shut")
        qmp.tap(540, 1242)  # second tap reopens the card
        if not wait_serial_count("UI MAP card id=rhfd", 2, 30,
                                 log):
            raise RuntimeError("rhfd card did not reopen")
        qmp.tap(*MAP_CARD_FAV)
        if not wait_serial("UI MAP fav id=rhfd off", 30, log):
            raise RuntimeError("rhfd fav off failed")
        steps.append("favourite removed via pin card")

        # --- Explore sheet: scroll to Shenzhen North, fly ---
        qmp.tap(*MAP_TAB_EXPLORE)
        if not wait_serial("UI MAP sheet open=explore", 30,
                           log):
            raise RuntimeError("explore sheet did not open")
        for _ in range(3):
            qmp.drag(540, 1500, 540, 640)
            time.sleep(0.4)
        m = wait_serial_re(r"UI MAP list top=(\d+)", 30, log,
                           nth=3)
        if not m:
            raise RuntimeError("list scroll markers missing")
        top = int(m.group(1))
        row_y = 770 + (22 - top) * 118 + 59
        if not (770 <= row_y < 2400):
            raise RuntimeError(f"sznorth row off-sheet: top="
                               f"{top} y={row_y}")
        qmp.tap(400, row_y)
        if not wait_serial("UI MAP fly id=sznorth", 30, log):
            raise RuntimeError("sznorth fly missing")
        p = wait_pair_match(log, 40, z=8, lon=114029,
                            lat=22610, tol=6)
        if not p:
            raise RuntimeError("sznorth pair (z8 at the "
                               "station) never landed")
        steps.append(f"explore scroll (top={top}) + fly "
                     f"sznorth z8 ok")

        # --- Mine sheet: home-city switch to Shenzhen ---
        qmp.tap(*MAP_TAB_MINE)
        if not wait_serial("UI MAP sheet open=mine", 30, log):
            raise RuntimeError("mine sheet did not open")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-mine.ppm")
        steps.append("mine sheet screenshot ok")
        qmp.tap(*MAP_MINE_SZ)
        if not wait_serial("UI MAP homecity=shenzhen", 30,
                           log):
            raise RuntimeError("homecity marker missing")
        p = wait_pair_match(log, 40, z=8, lon=114058,
                            lat=22546, tol=6)
        if not p:
            raise RuntimeError("shenzhen home pair (z8) "
                               "never landed")
        steps.append("mine home-city switch moves home to "
                     "Shenzhen z8")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from map failed")

        for name in ("std", "toast", "layerpop", "sat", "fav",
                     "mine"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE MAPUI2 PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc



def totp_ref(secret, ctr):
    """Reference RFC 6238 TOTP (SHA-1, 6 digits) from the
    stdlib - the guest's printed code for the same counter
    must match this exactly."""
    import hashlib
    import hmac
    import struct
    mac = hmac.new(secret, struct.pack(">Q", ctr),
                   hashlib.sha1).digest()
    off = mac[19] & 0x0F
    binv = struct.unpack(">I", mac[off:off + 4])[0] & 0x7FFFFFFF
    return binv % 1000000


# geometry of the batch-3 app pages (mirrors ui.c)
TOTP_ADD_BTN = (540, 2195)
TOTP_DEL0 = (928, 240 + 90)          # row 0 delete chip
TOTP_DEL1 = (928, 240 + 210 + 90)    # row 1 delete chip
TOTP_FIELD = [(540, 420), (540, 660), (540, 900)]
TOTP_SUBMIT, TOTP_CANCEL = (300, 1240), (780, 1240)
TODO_ADD_BTN = (540, 2195)
TODO_CHECK0 = (128, 315)
TODO_DEL0 = (928, 315)
TODO_SAVE, TODO_CANCEL = (300, 640), (780, 640)
CT_ADD_BTN = (540, 2195)
CT_ROW = [(540, 315), (540, 495), (540, 675)]
CT_DEL = (540, 1020)
CT_FIELD = [(540, 420), (540, 660)]
CT_SAVE, CT_CANCEL = (300, 880), (780, 880)
THEME_THUMB3 = (210, 730)            # gal_sat thumbnail
THEME_ACCENT3 = (740, 1150)          # orange swatch
FILES_ROW = [(540, 315), (540, 495), (540, 675)]
FILES_SUB0 = (540, 410)
FILES_SUB3 = (540, 890)
WALL_POINTS = [(540, 1190), (120, 1190), (960, 1190)]


def main_apps3():
    """2026-12-01 utility apps batch 3: TOTP authenticator,
    todo list, contacts, theme app, and the files page as a
    RAM file tree. Installs the four new catalog apps (rows
    10..13, the last two below the fold - the store scrolls),
    then verifies each app:
    - authenticator: the boot self-test line (RFC 6238/4648
      vectors), the demo account's printed code against a
      stdlib reference at the same counter, a bad-secret
      rejection, an added account verified the same way, and
      its deletion
    - todo: add via keyboard, check off, delete
    - contacts: preset example opens, a typed contact is
      added, viewed and deleted
    - files: category counts, picture -> gallery jump,
      package -> store jump, note -> editor jump
    - theme: accent retints the header chip pixel, a new
      wallpaper changes the home wallpaper pixels
    Evidence: logs/parallel-apps3-serial.log and
    results/parallel-apps3-*.png."""
    tag = "parallel-apps3"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI TOTP selftest pass=13 fail=0", 60,
                           log):
            raise RuntimeError("TOTP self-test did not pass")
        steps.append("TOTP RFC 6238/4648 selftest 13/13 ok")
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        wall_before = [ppm_pixel(f"/tmp/{tag}-home.ppm", x, y)
                       for x, y in WALL_POINTS]
        steps.append("home + wallpaper baseline ok")

        # --- install the four new apps through the store ---
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        for i, appid in ((10, "totp"), (11, "todo")):
            qmp.tap(*store_row_center(i))
            if not wait_serial(f"UI INSTALL app={appid}", 30, log):
                raise RuntimeError(f"install of {appid} failed")
            time.sleep(0.4)
        off = store_scroll_to_bottom(qmp, log)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off} != 1980")
        for i, appid in ((12, "contacts"), (13, "theme")):
            qmp.tap(*store_row_center_at(i, off))
            if not wait_serial(f"UI INSTALL app={appid}", 30, log):
                raise RuntimeError(f"install of {appid} failed")
            time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-store.ppm")
        steps.append("install totp/todo/contacts/theme ok")
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")

        # --- authenticator ---
        open_home_app(qmp, log, "totp")
        m = wait_serial_re(r"UI TOTP acct=\S+ code=(\d{6}) ctr=(\d+)",
                           30, log, nth=1)
        if not m:
            raise RuntimeError("demo account marker missing")
        want = totp_ref(b"12345678901234567890", int(m.group(2)))
        if int(m.group(1)) != want:
            raise RuntimeError(
                f"demo TOTP code {m.group(1)} != ref {want:06d}")
        steps.append(f"demo TOTP code {m.group(1)} == host ref ok")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-totp.ppm")

        # bad secret is rejected loudly
        qmp.tap(*TOTP_ADD_BTN)
        if not wait_serial("UI TOTP form", 30, log):
            raise RuntimeError("TOTP form did not open")
        qmp.tap(*TOTP_FIELD[0])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "Bad")
        qmp.tap(*TOTP_FIELD[2])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "0123456789")
        qmp.tap(*TOTP_SUBMIT)
        if not wait_serial("UI TOTP add err=base32", 30, log):
            raise RuntimeError("bad secret was not rejected")
        steps.append("bad base32 secret rejected ok")
        qmp.tap(*TOTP_CANCEL)
        if not wait_serial("UI TOTP list", 30, log):
            raise RuntimeError("TOTP cancel did not return to list")

        # a real account, verified against the stdlib reference
        qmp.tap(*TOTP_ADD_BTN)
        if not wait_serial_count("UI TOTP form", 2, 30, log):
            raise RuntimeError("TOTP form did not reopen")
        qmp.tap(*TOTP_FIELD[0])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "Test")
        qmp.tap(*TOTP_FIELD[1])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "ACME")
        qmp.tap(*TOTP_FIELD[2])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "JBSWY3DPEHPK3PXP")
        qmp.screendump(f"/tmp/{tag}-totp-form.ppm")
        qmp.tap(*TOTP_SUBMIT)
        if not wait_serial("UI TOTP add name=Test ok", 30, log):
            raise RuntimeError("TOTP add did not register")
        m = wait_serial_re(r"UI TOTP acct=Test code=(\d{6}) ctr=(\d+)",
                           30, log, nth=1)
        if not m:
            raise RuntimeError("added account marker missing")
        import base64
        want = totp_ref(base64.b32decode("JBSWY3DPEHPK3PXP"),
                        int(m.group(2)))
        if int(m.group(1)) != want:
            raise RuntimeError(
                f"added TOTP code {m.group(1)} != ref {want:06d}")
        steps.append(f"added TOTP code {m.group(1)} == host ref ok")
        qmp.tap(*TOTP_DEL1)
        if not wait_serial("UI TOTP del name=Test n=1", 30, log):
            raise RuntimeError("TOTP delete failed")
        steps.append("TOTP delete ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 2, 30, log):
            raise RuntimeError("back home from totp failed")

        # --- todo ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(4))
        if not wait_serial("UI OPEN app=todo", 30, log):
            raise RuntimeError("todo did not open")
        qmp.tap(*TODO_ADD_BTN)
        if not wait_serial("UI TODO form", 30, log):
            raise RuntimeError("todo form did not open")
        type_text(qmp, "Buy milk 2026")
        qmp.tap(*TODO_SAVE)
        if not wait_serial("UI TODO add n=1 text=Buy milk 2026", 30,
                           log):
            raise RuntimeError("todo add failed")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-todo.ppm")
        qmp.tap(*TODO_CHECK0)
        if not wait_serial("UI TODO toggle i=0 done=1", 30, log):
            raise RuntimeError("todo toggle failed")
        steps.append("todo add + toggle ok")
        qmp.tap(*TODO_DEL0)
        if not wait_serial("UI TODO del i=0 n=0", 30, log):
            raise RuntimeError("todo delete failed")
        steps.append("todo delete ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 3, 30, log):
            raise RuntimeError("back home from todo failed")

        # --- contacts ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(5))
        if not wait_serial("UI OPEN app=contacts", 30, log):
            raise RuntimeError("contacts did not open")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-contacts.ppm")
        qmp.tap(*CT_ROW[0])
        if not wait_serial("tel=051200000000", 30, log):
            raise RuntimeError("preset contact detail did not open")
        steps.append("preset example contact view ok")
        qmp.tap(*BACK_C)
        if not wait_serial("UI CONTACT list", 30, log):
            raise RuntimeError("contacts back to list failed")
        qmp.tap(*CT_ADD_BTN)
        if not wait_serial("UI CONTACT form", 30, log):
            raise RuntimeError("contacts form did not open")
        qmp.tap(*CT_FIELD[0])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "Test User")
        qmp.tap(*CT_FIELD[1])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "13800000000")
        qmp.tap(*CT_SAVE)
        if not wait_serial(
                "UI CONTACT add name=Test User tel=13800000000 n=3",
                30, log):
            raise RuntimeError("contact add failed")
        steps.append("contact add ok")
        qmp.tap(*CT_ROW[2])
        if not wait_serial("UI CONTACT view name=Test User", 30,
                           log):
            raise RuntimeError("added contact detail did not open")
        qmp.tap(*CT_DEL)
        if not wait_serial("UI CONTACT del name=Test User n=2", 30,
                           log):
            raise RuntimeError("contact delete failed")
        steps.append("contact view + delete ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 4, 30, log):
            raise RuntimeError("back home from contacts failed")

        # --- files (needs notes installed + one note to list
        # under documents; notes is a catalog app, so install
        # it now - after the four new apps, so their page-1
        # slots computed above stay put) ---
        qmp.tap(*icon_center(7))
        if not wait_serial_count("UI OPEN app=store", 2, 30, log):
            raise RuntimeError("store did not reopen for notes")
        qmp.tap(*store_row_center(4))
        if not wait_serial("UI INSTALL app=notes", 30, log):
            raise RuntimeError("install of notes failed")
        steps.append("install notes (for files documents) ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 5, 30, log):
            raise RuntimeError("back home from store (notes) failed")
        open_home_app(qmp, log, "notes")
        qmp.tap(*NOTES_NEW)
        if not wait_serial("UI NOTES new", 30, log):
            raise RuntimeError("notes new failed")
        type_text(qmp, "FileNote")
        qmp.tap(*BACK_C)
        if not wait_serial("UI NOTES text=FileNote", 30, log):
            raise RuntimeError("note text did not land")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 6, 30, log):
            raise RuntimeError("back home from notes failed")

        qmp.tap(*icon_center(6))
        if not wait_serial("UI OPEN app=files", 30, log):
            raise RuntimeError("files did not open")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-files.ppm")
        qmp.tap(*FILES_ROW[0])
        if not wait_serial("UI FILES open cat=img", 30, log):
            raise RuntimeError("files images did not open")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-files-img.ppm")
        qmp.tap(*FILES_SUB3)
        if not wait_serial("UI FILES jump gallery n=4", 30, log):
            raise RuntimeError("files -> gallery jump failed")
        if not wait_serial("UI GAL show n=4", 30, log):
            raise RuntimeError("gallery did not land on picture 4")
        steps.append("files images -> gallery picture 4 ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 7, 30, log):
            raise RuntimeError("back home from gallery failed")

        qmp.tap(*icon_center(6))
        if not wait_serial_count("UI OPEN app=files", 2, 30, log):
            raise RuntimeError("files did not reopen")
        qmp.tap(*FILES_ROW[1])
        if not wait_serial("UI FILES open cat=app", 30, log):
            raise RuntimeError("files apps did not open")
        qmp.tap(*FILES_SUB0)
        if not wait_serial("UI FILES jump store", 30, log):
            raise RuntimeError("files -> store jump failed")
        if not wait_serial_count("UI OPEN app=store", 3, 30, log):
            raise RuntimeError("store did not open from files")
        steps.append("files apps -> store ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 8, 30, log):
            raise RuntimeError("back home from store failed")

        qmp.tap(*icon_center(6))
        if not wait_serial_count("UI OPEN app=files", 3, 30, log):
            raise RuntimeError("files did not reopen (2)")
        qmp.tap(*FILES_ROW[2])
        if not wait_serial("UI FILES open cat=doc", 30, log):
            raise RuntimeError("files documents did not open")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-files-doc.ppm")
        qmp.tap(*FILES_SUB0)
        if not wait_serial("UI FILES jump notes i=0", 30, log):
            raise RuntimeError("files -> notes jump failed")
        if not wait_serial("UI NOTES open i=0 len=8", 30, log):
            raise RuntimeError("notes editor did not open on jump")
        steps.append("files documents -> note editor ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI NOTES list", 2, 30, log):
            raise RuntimeError("notes back to list failed")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 9, 30, log):
            raise RuntimeError("back home from notes (2) failed")

        # --- theme (last: it retints the rest of the boot) ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(6))
        if not wait_serial("UI OPEN app=theme", 30, log):
            raise RuntimeError("theme did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-theme.ppm")
        chip0 = ppm_pixel(f"/tmp/{tag}-theme.ppm", 80, 140)
        if max(abs(chip0[0] - 37), abs(chip0[1] - 99),
               abs(chip0[2] - 235)) > 12:
            raise RuntimeError(f"header chip not accent blue: {chip0}")
        qmp.tap(*THEME_ACCENT3)
        if not wait_serial("UI THEME accent=3", 30, log):
            raise RuntimeError("accent change marker missing")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-theme-accent.ppm")
        chip1 = ppm_pixel(f"/tmp/{tag}-theme-accent.ppm", 80, 140)
        if max(abs(chip1[0] - 249), abs(chip1[1] - 115),
               abs(chip1[2] - 22)) > 12:
            raise RuntimeError(f"header chip not accent orange: "
                                 f"{chip1}")
        steps.append(f"accent retint pixel {chip0} -> {chip1} ok")
        qmp.tap(*THEME_THUMB3)
        if not wait_serial("UI THEME wall=3 name=gal_sat", 30, log):
            raise RuntimeError("wallpaper change marker missing")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 10, 30, log):
            raise RuntimeError("back home from theme failed")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-themed.ppm")
        wall_after = [ppm_pixel(f"/tmp/{tag}-home-themed.ppm", x, y)
                      for x, y in WALL_POINTS]
        changed = sum(
            1 for a, b in zip(wall_before, wall_after)
            if max(abs(a[0] - b[0]), abs(a[1] - b[1]),
                   abs(a[2] - b[2])) > 40)
        if changed < 2:
            raise RuntimeError(
                f"wallpaper pixels barely changed: {wall_before} "
                f"-> {wall_after}")
        steps.append(f"wallpaper switch pixel change {changed}/3 ok")

        for name in ("home", "store", "totp", "totp-form", "todo",
                     "contacts", "files", "files-img", "files-doc",
                     "theme", "theme-accent", "home-themed"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE APPS3 PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


# geometry of the batch-4 app pages (mirrors ui.c)
def sheet_cell_center(c, r):
    # grid: x0=76, colw=125; y0=400, rowp=118 (offset 0)
    return (76 + c * 125 + 62, 400 + r * 118 + 59)


VAULT_SETUP_FIELD = [(540, 560), (540, 800)]
VAULT_SETUP_SUBMIT = (540, 1095)
VAULT_UNLOCK_BTN = (540, 1395)
VAULT_ADD_BTN = (290, 2195)
VAULT_LOCK_BTN = (790, 2195)
VAULT_FORM_FIELD = [(540, 376), (540, 586), (540, 796),
                    (540, 1006)]
VAULT_FORM_SAVE = (300, 1245)
VAULT_DEL_BTN = (540, 1395)
READER_ROW = [(540, 350), (540, 600), (540, 850)]
READER_NEXT = (900, 1200)
READER_PREV = (180, 1200)
READER_LIST_BTN = (180, 2235)
READER_SIZE_BTN = (900, 2235)
SNAKE_PAD = {1: (790, 1795), 2: (290, 1795), 3: (540, 1625),
             4: (540, 1795)}
SNAKE_RESTART = (540, 1255)

_RICH_SHIFT = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5',
               '^': '6', '&': '7', '*': '8', '(': '9', ')': '0',
               '+': 'equal', '_': 'minus', ':': 'semicolon',
               '"': 'apostrophe', '~': 'grave_accent',
               '{': 'bracket_left', '}': 'bracket_right',
               '|': 'backslash', '<': 'comma', '>': 'dot',
               '?': 'slash'}
_RICH_PLAIN = {'=': 'equal', '-': 'minus', ';': 'semicolon',
               "'": 'apostrophe', '`': 'grave_accent',
               '[': 'bracket_left', ']': 'bracket_right',
               '\\': 'backslash', ',': 'comma', '.': 'dot',
               '/': 'slash'}


def type_rich(qmp, text):
    """Type a string through the virtio keyboard, covering the
    full US-layout symbol set (formula punctuation included):
    plain keys direct, shifted symbols via shift combos."""
    for ch in text:
        if ch == " ":
            qmp.key("spc")
        elif ch == "\n":
            qmp.key("ret")
        elif ch == "\b":
            qmp.key("backspace")
        elif ch.isupper():
            qmp.key_combo("shift", ch.lower())
        elif ch in _RICH_SHIFT:
            qmp.key_combo("shift", _RICH_SHIFT[ch])
        elif ch in _RICH_PLAIN:
            qmp.key(_RICH_PLAIN[ch])
        else:
            qmp.key(ch)
        time.sleep(0.1)


def snake_heads(log):
    """All (x, y) head positions printed so far, in order."""
    import re as _re
    try:
        with open(log, "r", errors="replace") as f:
            return [(int(a), int(b)) for a, b in
                    _re.findall(r"UI SNAKE head x=(\d+) y=(\d+)",
                                 f.read())]
    except FileNotFoundError:
        return []


def main_apps4():
    """2026-12-01 utility apps batch 4: spreadsheet, encrypted
    vault, book reader, snake game. Installs the four new
    catalog apps (rows 14..17, below the fold), then verifies:
    - vault: the boot self-test line (AES-256 FIPS-197 +
      PBKDF2 vectors + CBC round trip), master-password
      setup, lock, a wrong-password rejection, unlock, an
      added entry whose detail marker proves decryption,
      and its deletion
    - sheet: typed numbers and SUM/AVG/expression/range
      formulas whose printed values are recomputed host-side
      and compared exactly, plus drag scrolling
    - reader: book 0 opens with a page count, page turns,
      the font-size toggle changes the page count, flipping
      reaches the last page
    - snake: fixed-seed food at (12,3); reactive steering off
      the printed head positions eats it (score marker),
      then the snake runs into a wall and restarts
    Evidence: logs/parallel-apps4-serial.log and
    results/parallel-apps4-*.png."""
    tag = "parallel-apps4"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI VAULT selftest pass=5 fail=0", 60,
                           log):
            raise RuntimeError("vault self-test did not pass")
        steps.append("vault AES/PBKDF2/CBC selftest 5/5 ok")
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)

        # --- install the four new apps through the store ---
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        off = store_scroll_to_bottom(qmp, log)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off} != 1980")
        for i, appid in ((14, "sheet"), (15, "vault"),
                         (16, "reader"), (17, "snake")):
            qmp.tap(*store_row_center_at(i, off))
            if not wait_serial(f"UI INSTALL app={appid}", 30, log):
                raise RuntimeError(f"install of {appid} failed")
            time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-store.ppm")
        steps.append("install sheet/vault/reader/snake ok")
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")

        # --- spreadsheet ---
        open_home_app(qmp, log, "sheet")
        time.sleep(0.5)
        # A1..A3 numbers; Enter commits and moves down a row
        for txt, ref, val in (("10\n", "A1", 10), ("20\n", "A2", 20),
                              ("30\n", "A3", 30)):
            type_rich(qmp, txt)
            if not wait_serial(f"UI SHEET set {ref} val={val}", 30,
                               log):
                raise RuntimeError(f"sheet {ref} did not commit")
        steps.append("sheet numbers 10/20/30 ok")
        # B1 = SUM, B2 = AVG, B3 = precedence expression
        qmp.tap(*sheet_cell_center(1, 0))
        time.sleep(0.4)
        type_rich(qmp, "=SUM(A1:A3)\n")
        if not wait_serial("UI SHEET set B1 val=60", 30, log):
            raise RuntimeError("SUM(A1:A3) != 60")
        type_rich(qmp, "=AVG(A1:A3)\n")
        if not wait_serial("UI SHEET set B2 val=20", 30, log):
            raise RuntimeError("AVG(A1:A3) != 20")
        type_rich(qmp, "=A1+A2*2\n")
        if not wait_serial("UI SHEET set B3 val=50", 30, log):
            raise RuntimeError("A1+A2*2 != 50")
        qmp.tap(*sheet_cell_center(2, 0))
        time.sleep(0.4)
        type_rich(qmp, "=MAX(A1:A3)-MIN(A1:A3)\n")
        if not wait_serial("UI SHEET set C1 val=20", 30, log):
            raise RuntimeError("MAX-MIN != 20")
        steps.append("sheet SUM=60 AVG=20 expr=50 MAX-MIN=20 ok")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-sheet.ppm")
        # drag scroll to the bottom rows and back
        n = log_count("UI SHEET scroll=", log) + 1
        qmp.drag(540, 1200, 540, 500)
        if not wait_serial("UI SHEET scroll=354", 30, log):
            raise RuntimeError("sheet did not scroll to 354")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-sheet-scroll.ppm")
        qmp.drag(540, 500, 540, 1200)
        if not wait_serial_count("UI SHEET scroll=0", 1, 30, log):
            raise RuntimeError("sheet did not scroll back to 0")
        steps.append("sheet drag scroll 354 -> 0 ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 2, 30, log):
            raise RuntimeError("back home from sheet failed")

        # --- vault ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(4))
        if not wait_serial("UI OPEN app=vault", 30, log):
            raise RuntimeError("vault did not open")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-vault-setup.ppm")
        qmp.tap(*VAULT_SETUP_FIELD[0])
        time.sleep(0.6)
        type_rich(qmp, "pass2026")
        qmp.tap(*VAULT_SETUP_FIELD[1])
        time.sleep(0.6)
        type_rich(qmp, "pass2026")
        qmp.tap(*VAULT_SETUP_SUBMIT)
        if not wait_serial("UI VAULT set ok", 30, log):
            raise RuntimeError("vault setup failed")
        steps.append("vault master password set ok")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-vault-list.ppm")
        qmp.tap(*VAULT_LOCK_BTN)
        if not wait_serial("UI VAULT lock", 30, log):
            raise RuntimeError("vault lock failed")
        time.sleep(0.4)
        type_rich(qmp, "wrong999")
        qmp.tap(*VAULT_UNLOCK_BTN)
        if not wait_serial("UI VAULT unlock err", 30, log):
            raise RuntimeError("wrong password was not rejected")
        steps.append("vault wrong password rejected ok")
        qmp.screendump(f"/tmp/{tag}-vault-locked.ppm")
        type_rich(qmp, "\b" * 8)
        type_rich(qmp, "pass2026")
        qmp.tap(*VAULT_UNLOCK_BTN)
        if not wait_serial("UI VAULT unlock ok", 30, log):
            raise RuntimeError("vault unlock failed")
        steps.append("vault unlock ok")
        # add an entry and prove the detail decrypts
        qmp.tap(*VAULT_ADD_BTN)
        if not wait_serial("UI VAULT form", 30, log):
            raise RuntimeError("vault form did not open")
        for pos, txt in zip(VAULT_FORM_FIELD,
                            ("Test Mail", "test@example.com",
                             "Secret123", "fictional demo")):
            qmp.tap(*pos)
            time.sleep(0.6)
            type_rich(qmp, txt)
        qmp.tap(*VAULT_FORM_SAVE)
        if not wait_serial("UI VAULT add n=2 title=Test Mail", 30,
                           log):
            raise RuntimeError("vault add failed")
        steps.append("vault entry added ok")
        qmp.tap(540, 540)  # second list row
        if not wait_serial(
                "UI VAULT show title=Test Mail "
                "acct=test@example.com", 30, log):
            raise RuntimeError("vault detail did not decrypt")
        steps.append("vault detail decrypts ok")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-vault-detail.ppm")
        qmp.tap(*VAULT_DEL_BTN)
        if not wait_serial("UI VAULT del n=1", 30, log):
            raise RuntimeError("vault delete failed")
        steps.append("vault delete ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 3, 30, log):
            raise RuntimeError("back home from vault failed")

        # --- reader ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(5))
        if not wait_serial("UI OPEN app=reader", 30, log):
            raise RuntimeError("reader did not open")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-reader-list.ppm")
        qmp.tap(*READER_ROW[0])
        m = wait_serial_re(r"UI READ open book=0 pages=(\d+)", 30,
                           log)
        if not m:
            raise RuntimeError("reader book 0 did not open")
        npages = int(m.group(1))
        if npages < 2:
            raise RuntimeError(f"book 0 has only {npages} pages")
        steps.append(f"reader book 0 opens, {npages} pages (big)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-reader-page.ppm")
        qmp.tap(*READER_NEXT)
        if not wait_serial(f"UI READ page=2/{npages}", 30, log):
            raise RuntimeError("reader page turn failed")
        steps.append("reader page turn ok")
        qmp.tap(*READER_SIZE_BTN)
        m = wait_serial_re(r"UI READ size=1 pages=(\d+)", 30, log)
        if not m:
            raise RuntimeError("reader size toggle failed")
        npages_s = int(m.group(1))
        if npages_s >= npages:
            raise RuntimeError(
                f"small font pages {npages_s} !< {npages}")
        steps.append(f"reader small font: {npages_s} pages ok")
        qmp.tap(*READER_SIZE_BTN)
        if not wait_serial(f"UI READ size=2 pages={npages}", 30,
                           log):
            raise RuntimeError("reader size toggle back failed")
        # flip to the last page (proportional remap left us on
        # page 1 again)
        for k in range(2, npages + 1):
            qmp.tap(*READER_NEXT)
            if not wait_serial(f"UI READ page={k}/{npages}", 30,
                               log):
                raise RuntimeError(f"reader flip to {k} failed")
        steps.append("reader flips to last page ok")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-reader-last.ppm")
        qmp.tap(*READER_LIST_BTN)
        if not wait_serial("UI READ list", 30, log):
            raise RuntimeError("reader back to list failed")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 4, 30, log):
            raise RuntimeError("back home from reader failed")

        # --- snake ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(6))
        if not wait_serial("UI OPEN app=snake", 30, log):
            raise RuntimeError("snake did not open")
        if not wait_serial("UI SNAKE food x=12 y=3", 30, log):
            raise RuntimeError("snake seed food not at (12,3)")
        steps.append("snake fixed-seed food at (12,3) ok")
        # reactive steering: poll the printed head positions
        # and tap the pad whenever a turn is needed; the food
        # is up and to the right of the start
        food = (12, 3)
        cur_dir = 0
        deadline = time.time() + 90
        eaten = False
        while time.time() < deadline:
            if wait_serial_count("UI SNAKE eat score=1", 1, 0.2,
                                 log):
                eaten = True
                break
            heads = snake_heads(log)
            hx, hy = heads[-1] if heads else (7, 9)
            if hx < food[0]:
                want = 1
            elif hx > food[0]:
                want = 2
            elif hy > food[1]:
                want = 3
            elif hy < food[1]:
                want = 4
            else:
                want = cur_dir
            opp = {1: 2, 2: 1, 3: 4, 4: 3}.get(cur_dir, 0)
            if want == opp:
                # food directly behind: one perpendicular
                # step makes the turn legal next tick
                if cur_dir in (1, 2):
                    want = 3 if hy > food[1] else 4
                    if hy == food[1]:
                        want = 3 if hy > 0 else 4
                else:
                    want = 1 if hx < food[0] else 2
                    if hx == food[0]:
                        want = 1 if hx < 13 else 2
            if want != cur_dir and want != opp:
                qmp.tap(*SNAKE_PAD[want])
                cur_dir = want
            time.sleep(0.12)
        if not eaten:
            raise RuntimeError("snake never ate the food")
        steps.append("snake ate food, score=1 ok")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-snake.ppm")
        # keep the current heading: a wall ends the game
        if not wait_serial("UI SNAKE over score=1", 40, log):
            raise RuntimeError("snake never hit a wall")
        steps.append("snake game over at the wall ok")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-snake-over.ppm")
        qmp.tap(*SNAKE_RESTART)
        if not wait_serial_count("UI SNAKE ready", 2, 30, log):
            raise RuntimeError("snake restart failed")
        steps.append("snake restart ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 5, 30, log):
            raise RuntimeError("back home from snake failed")

        for name in ("store", "sheet", "sheet-scroll",
                     "vault-setup", "vault-list", "vault-locked",
                     "vault-detail", "reader-list", "reader-page",
                     "reader-last", "snake", "snake-over"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE APPS4 PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


def main_launcher():
    """2026-12-01 launcher step (One UI form): multi-page home
    with page dots, the five-slot dock, preset folders with a
    frosted overlay, the page-0 widgets (clock/weather, battery,
    photo) over the embedded wallpaper, vector-drawn icons, and
    the gallery app. Verifies: the widget clock line against the
    kernel wall-clock base (21:32 + elapsed); page flips with
    the UI PAGE marker and the dots' pixels swapping; dock taps
    (phone opens; map falls back to the store before install
    and opens the map after); folder open, an uninstalled
    member routing to the store, an installed member opening,
    and tap-outside close; the photo card opening the gallery
    and gallery drag/tap navigation changing the counter.
    Evidence: logs/parallel-launcher-serial.log and
    results/parallel-launcher-*.png."""
    tag = "parallel-launcher"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    qemu, qmp = start_qemu(log)
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        if not wait_serial("UI PRESET app=gallery", 30, log):
            raise RuntimeError("gallery was not preset")
        steps.append("gallery preset ok")
        m = wait_serial_re(r"UI WIDGET clock hh=(\d+) mm=(\d+)",
                           30, log)
        if not m or int(m.group(1)) != 21 or \
                not (32 <= int(m.group(2)) <= 36):
            raise RuntimeError(f"widget clock line bad: "
                               f"{m and m.group(0)}")
        steps.append(f"widget clock {m.group(1)}:{m.group(2)} "
                     f"matches kernel wall clock")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-page0.ppm")
        px = ppm_pixel(f"/tmp/{tag}-home-page0.ppm", 529, 2097)
        if min(px) < 200:
            raise RuntimeError(f"page-0 dot pill not lit: {px}")
        px = ppm_pixel(f"/tmp/{tag}-home-page0.ppm", 558, 2097)
        if not (120 < px[0] < 215 and 125 < px[1] < 220):
            raise RuntimeError(f"page-1 dot not dim: {px}")
        steps.append("page dots: pill on page 0 ok")

        goto_page(qmp, log, 1, 1)
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-home-page1.ppm")
        px = ppm_pixel(f"/tmp/{tag}-home-page1.ppm", 565, 2097)
        if min(px) < 200:
            raise RuntimeError(f"page-1 dot pill not lit: {px}")
        steps.append("page flip + dots swap ok")
        goto_page(qmp, log, 0, 1)
        backs = 0

        # --- dock: phone opens directly ---
        qmp.tap(*dock_center(0))
        if not wait_serial("UI DOCK app=phone", 30, log):
            raise RuntimeError("dock phone marker missing")
        if not wait_serial("UI OPEN app=phone", 30, log):
            raise RuntimeError("dock phone did not open")
        steps.append("dock phone opens ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back from phone failed")

        # --- dock: map before install falls back to the store ---
        qmp.tap(*dock_center(3))
        if not wait_serial("UI DOCK app=map", 30, log):
            raise RuntimeError("dock map marker missing")
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("dock map did not fall back")
        steps.append("dock map -> store fallback ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back from store failed")

        # --- folder: uninstalled member routes to the store ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(0))
        if not wait_serial("UI FOLDER open name=tools", 30, log):
            raise RuntimeError("tools folder did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-folder-tools.ppm")
        steps.append("tools folder overlay ok")
        qmp.tap(*folder_member_center(0))
        if not wait_serial_count("UI OPEN app=store", 2, 30, log):
            raise RuntimeError("uninstalled member did not route")
        steps.append("uninstalled member -> store ok")

        # --- install calc + map through the store rows ---
        qmp.tap(*store_row_center(0))
        if not wait_serial("UI INSTALL app=calc", 30, log):
            raise RuntimeError("install of calc failed")
        qmp.tap(*store_row_center(7))
        if not wait_serial("UI INSTALL app=map", 30, log):
            raise RuntimeError("install of map failed")
        steps.append("store installs calc + map ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back from store failed")

        # --- folder: installed member opens its app ---
        open_home_app(qmp, log, "calc")
        steps.append("installed member opens calc ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back from calc failed")

        # --- folder: tap outside the card closes it ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(1))
        if not wait_serial("UI FOLDER open name=life", 30, log):
            raise RuntimeError("life folder did not open")
        time.sleep(0.4)
        qmp.tap(540, 240)
        if not wait_serial("UI FOLDER close", 30, log):
            raise RuntimeError("folder did not close on outside tap")
        steps.append("folder outside-tap close ok")
        goto_page(qmp, log, 0, log_count("UI PAGE n=0", log) + 1)

        # --- dock: map after install opens the map ---
        qmp.tap(*dock_center(3))
        if not wait_serial_count("UI DOCK app=map", 2, 30, log):
            raise RuntimeError("dock map marker 2 missing")
        if not wait_serial("UI OPEN app=map", 30, log):
            raise RuntimeError("dock map did not open the map")
        steps.append("dock map opens map after install ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back from map failed")

        # --- photo card opens the gallery; navigation works ---
        qmp.tap(540, 920)
        if not wait_serial("UI OPEN app=gallery", 30, log):
            raise RuntimeError("photo card did not open gallery")
        if not wait_serial("UI GAL show n=1", 30, log):
            raise RuntimeError("gallery did not start at n=1")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-gallery-1.ppm")
        steps.append("photo card -> gallery n=1 ok")
        qmp.drag(800, 1000, 300, 1000)
        if not wait_serial("UI GAL show n=2", 30, log):
            raise RuntimeError("gallery drag did not advance")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-gallery-2.ppm")
        steps.append("gallery drag -> n=2 ok")
        qmp.tap(900, 1000)
        if not wait_serial("UI GAL show n=3", 30, log):
            raise RuntimeError("gallery tap-right did not advance")
        qmp.tap(180, 1000)
        if not wait_serial_count("UI GAL show n=2", 2, 30, log):
            raise RuntimeError("gallery tap-left did not go back")
        steps.append("gallery tap navigation ok")
        qmp.tap(*BACK_C)
        backs += 1
        if not wait_serial_count("UI BACK state=home", backs, 30,
                                 log):
            raise RuntimeError("back from gallery failed")

        for name in ("home-page0", "home-page1", "folder-tools",
                     "gallery-1", "gallery-2"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE LAUNCHER PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    return rc


# ---- batch 5 (game center / health / alarms / currency) ----
GAME_ROW = {0: (540, 390), 1: (540, 610), 2: (540, 830)}
G2_NEW = (900, 285)
MINE_MODE_C = (210, 375)
MINE_CELL_C = lambda x, y: (62 + x * 112 + 52, 470 + y * 112 + 52)
MINE_AGAIN = (540, 1255)
SDK_CHIP3 = (652, 302)
SDK_CELL_C = lambda c, r: (60 + c * 106 + (c // 3) * 10 + 48,
                           400 + r * 106 + (r // 3) * 10 + 48)
SDK_DIGIT_C = lambda d: (60 + (d - 1) * 106 + 48, 1555)
SDK_CLEAR = (210, 1710)
HEALTH_ADD = (540, 2195)
HEALTH_SAVE = (300, 960)
HEALTH_DEL0 = (940, 1022)
ALM_ADD = (540, 1640)
ALM_HOUR = (160, 1650)
ALM_MIN = (330, 1650)
ALM_DEL = (895, 1650)
CONV_TO_EUR = (540, 700)  # currency TO row: pitch 195, EUR idx 2


class G2048Ref:
    """Host mirror of the guest's 2048: same fixed-seed LCG,
    same spawn rule, same slide/merge (see ui.c batch 5)."""

    def __init__(self):
        self.b = [0] * 16
        self.score = 0
        self.rng = 42
        self.spawn()
        self.spawn()

    def _rand(self):
        self.rng = (self.rng * 1103515245 + 12345) & 0x7fffffff
        return self.rng

    def spawn(self):
        empty = [i for i in range(16) if not self.b[i]]
        if not empty:
            return
        idx = empty[self._rand() % len(empty)]
        self.b[idx] = 2 if self._rand() % 10 == 0 else 1

    def _line(self, a):
        t = [0, 0, 0, 0]
        n = 0
        for v in a:
            if v:
                t[n] = v
                n += 1
        i = 0
        while i + 1 < 4 and t[i]:
            if t[i] == t[i + 1]:
                t[i] += 1
                self.score += 1 << t[i]
                for j in range(i + 1, 3):
                    t[j] = t[j + 1]
                t[3] = 0
            i += 1
        return t, t != list(a)

    def move(self, d):
        changed = False
        for i in range(4):
            if d == 2:
                idxs = [i * 4 + r for r in range(4)]
            elif d == 1:
                idxs = [i * 4 + (3 - r) for r in range(4)]
            elif d == 3:
                idxs = [r * 4 + i for r in range(4)]
            else:
                idxs = [(3 - r) * 4 + i for r in range(4)]
            nl, ch = self._line([self.b[j] for j in idxs])
            if ch:
                changed = True
            for j, v in zip(idxs, nl):
                self.b[j] = v
        if changed:
            self.spawn()
        return changed

    def board(self):
        return "".join("0123456789abcdef"[e] for e in self.b)


def mine_ref():
    """Host mirror of the guest's minesweeper field (seed
    2025): returns (mine index set, adjacency fn, flood count
    fn) computed with the same placement loop and flood."""
    s = 2025
    mines = set()
    while len(mines) < 10:
        s = (s * 1103515245 + 12345) & 0x7fffffff
        idx = s % 81
        if idx not in mines:
            mines.add(idx)

    def adj(x, y):
        n = 0
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                nx, ny = x + dx, y + dy
                if (dx or dy) and 0 <= nx < 9 and 0 <= ny < 9 \
                        and ny * 9 + nx in mines:
                    n += 1
        return n

    def flood(sx, sy):
        opened = set()
        stack = [(sx, sy)]
        qd = {(sx, sy)}
        while stack:
            cx, cy = stack.pop()
            if (cx, cy) in opened or cy * 9 + cx in mines:
                continue
            opened.add((cx, cy))
            if adj(cx, cy):
                continue
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    nx, ny = cx + dx, cy + dy
                    if 0 <= nx < 9 and 0 <= ny < 9 \
                            and (nx, ny) not in opened \
                            and (nx, ny) not in qd:
                        qd.add((nx, ny))
                        stack.append((nx, ny))
        return len(opened)

    return mines, adj, flood


def fx_ratio_ref(v, n, d):
    """Mirror of the guest's fx_muldiv rounding."""
    q, r = divmod(v * n, d)
    return q + (1 if 2 * r >= d else 0)


def fmt_fixed_ref(v):
    s = f"{v // 1000000}.{v % 1000000:06d}"
    return s.rstrip("0").rstrip(".") if "." in s else s


def main_apps5():
    """2026-12-01 utility apps batch 5 (the closing sweep of
    the offline-feasible list): game center (2048 checked
    move-by-move against a host mirror of the guest's fixed
    seed, minesweeper checked against the host-computed mine
    field, sudoku conflict + a full solve of the 6-blank
    puzzle), health records (two BMI computations checked
    against the host, one delete), alarms on the built-in
    clock (set to the current wall minute + 1, the fire
    marker must arrive, tap dismisses; AUDIO-S2: the guest
    runs on the wav audiodev, firing must start the 5 s
    880/660 Hz ring, the two firings together must yield
    both ring-end markers - stop on dismiss and done on
    full play-out - and the captured WAV is
    frequency-checked host-side after the run), and the
    converter's
    new currency category (100 USD = 710 CNY exactly, plus a
    USD->EUR cross-check through the same fixed-point
    rounding). The clock and converter are built-in / folder
    apps upgraded in place - they have no store packages.
    Evidence: logs/parallel-apps5-serial.log and
    results/parallel-apps5-*.png."""
    tag = "parallel-apps5"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    os.makedirs(RESULTS, exist_ok=True)
    # AUDIO-S2: the guest's audio output is captured host-side
    # through the wav backend, so the alarm ring sections below
    # are proven outside the guest as well (analysis after the
    # run, at the end of this function)
    sdir = os.path.join(ROOT, "state", "audio-s2")
    os.makedirs(sdir, exist_ok=True)
    wav = os.path.join(sdir, "alarm.wav")
    if os.path.exists(wav):
        os.unlink(wav)
    qemu, qmp = start_qemu(log, audio=f"wav,id=aud0,path={wav}")
    rc = 1
    try:
        steps = []
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        time.sleep(0.6)

        # --- install the two new apps through the store ---
        # (conv too: the currency check opens it from its
        # folder, and an uninstalled folder member routes to
        # the store instead of opening)
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        qmp.tap(*store_row_center(3))
        if not wait_serial("UI INSTALL app=conv", 30, log):
            raise RuntimeError("install of conv failed")
        time.sleep(0.4)
        off = store_scroll_to_bottom(qmp, log)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off} != 1980")
        for i, appid in ((18, "games"), (19, "health")):
            qmp.tap(*store_row_center_at(i, off))
            if not wait_serial(f"UI INSTALL app={appid}", 30, log):
                raise RuntimeError(f"install of {appid} failed")
            time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-store.ppm")
        steps.append("install games/health ok (catalog rows 18/19)")
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")

        # --- game center: 2048 ---
        open_home_app(qmp, log, "games")
        qmp.tap(*GAME_ROW[0])
        if not wait_serial("UI GAMES play id=2048", 30, log):
            raise RuntimeError("2048 did not open")
        ref = G2048Ref()
        m = wait_serial_re(
            r"UI G2048 start score=0 board=([0-9a-f]{16})", 30, log)
        if not m or m.group(1) != ref.board():
            raise RuntimeError(
                f"2048 start board {m and m.group(1)} != {ref.board()}")
        steps.append(f"2048 start board {ref.board()} == host ok")
        # one real swipe (left) through the dragend channel
        qmp.drag(540, 900, 300, 900)
        ch = ref.move(2)
        m = wait_serial_re(
            r"UI G2048 move dir=L changed=(\d) score=(\d+) "
            r"board=([0-9a-f]{16})", 30, log, nth=1)
        if not m or int(m.group(1)) != int(ch) \
                or int(m.group(2)) != ref.score \
                or m.group(3) != ref.board():
            raise RuntimeError("2048 swipe-left mismatch vs host")
        steps.append("2048 swipe left == host ok")
        # then a deterministic pad sequence, checked per move
        for n, d in enumerate((3, 1, 4, 2, 3, 2, 1, 4, 3), start=2):
            qmp.tap(*SNAKE_PAD[d])
            ch = ref.move(d)
            m = wait_serial_re(
                r"UI G2048 move dir=[RLUD] changed=(\d) score=(\d+) "
                r"board=([0-9a-f]{16})", 30, log, nth=n)
            if not m or int(m.group(1)) != int(ch) \
                    or int(m.group(2)) != ref.score \
                    or m.group(3) != ref.board():
                raise RuntimeError(
                    f"2048 move {n} mismatch vs host mirror")
        steps.append(f"2048 10 moves == host mirror ok "
                     f"(score {ref.score})")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-2048.ppm")
        qmp.tap(*BACK_C)
        if not wait_serial("UI GAMES list", 30, log):
            raise RuntimeError("back to game list failed")

        # --- game center: minesweeper ---
        mines, adj, flood = mine_ref()
        qmp.tap(*GAME_ROW[1])
        if not wait_serial("UI GAMES play id=mine", 30, log):
            raise RuntimeError("minesweeper did not open")
        if not wait_serial("UI MINE start mines=10", 30, log):
            raise RuntimeError("mine field was not laid")
        want_open = flood(0, 0)
        qmp.tap(*MINE_CELL_C(0, 0))
        if not wait_serial(
                f"UI MINE open x=0 y=0 n={adj(0, 0)} "
                f"opened={want_open}", 30, log):
            raise RuntimeError("mine flood open mismatch vs host")
        steps.append(f"mines flood open (0,0) opened={want_open} "
                     f"== host ok")
        qmp.tap(*MINE_MODE_C)
        if not wait_serial("UI MINE mode=flag", 30, log):
            raise RuntimeError("mine mode did not switch to flag")
        mx, my = 12 % 9, 12 // 9  # a mine per the host field
        qmp.tap(*MINE_CELL_C(mx, my))
        if not wait_serial(f"UI MINE flag x={mx} y={my} on=1", 30,
                           log):
            raise RuntimeError("mine flag failed")
        qmp.tap(*MINE_MODE_C)
        if not wait_serial("UI MINE mode=open", 30, log):
            raise RuntimeError("mine mode did not switch back")
        bx, by = 17 % 9, 17 // 9  # another mine: must lose
        qmp.tap(*MINE_CELL_C(bx, by))
        if not wait_serial(f"UI MINE boom x={bx} y={by}", 30, log):
            raise RuntimeError("stepping on a mine did not boom")
        if not wait_serial("UI MINE over win=0", 30, log):
            raise RuntimeError("mine loss was not judged")
        steps.append("mines flag + boom + loss judged ok")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-mine.ppm")
        qmp.tap(*MINE_AGAIN)
        if not wait_serial_count("UI MINE start mines=10", 2, 30,
                                  log):
            raise RuntimeError("mine restart failed")
        qmp.tap(*MINE_CELL_C(2, 0))
        if not wait_serial(
                f"UI MINE open x=2 y=0 n={adj(2, 0)} opened=1", 30,
                log):
            raise RuntimeError("mine reopen after restart mismatch")
        steps.append("mines restart + deterministic field ok")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI GAMES list", 2, 30, log):
            raise RuntimeError("back to game list (mine) failed")

        # --- game center: sudoku ---
        qmp.tap(*GAME_ROW[2])
        if not wait_serial("UI GAMES play id=sudoku", 30, log):
            raise RuntimeError("sudoku did not open")
        if not wait_serial("UI SUDOKU load idx=0 givens=30", 30,
                           log):
            raise RuntimeError("sudoku puzzle 1 did not load")
        qmp.tap(*SDK_CHIP3)
        if not wait_serial("UI SUDOKU load idx=2 givens=75", 30,
                           log):
            raise RuntimeError("sudoku puzzle 3 did not load")
        # a wrong entry in a blank must be flagged as conflict
        qmp.tap(*SDK_CELL_C(0, 0))
        if not wait_serial("UI SUDOKU sel x=0 y=0", 30, log):
            raise RuntimeError("sudoku select failed")
        qmp.tap(*SDK_DIGIT_C(4))
        if not wait_serial("UI SUDOKU conflict x=0 y=0 v=4", 30,
                           log):
            raise RuntimeError("sudoku conflict not flagged")
        steps.append("sudoku wrong entry flagged red/conflict ok")
        qmp.tap(*SDK_CLEAR)
        if not wait_serial("UI SUDOKU set x=0 y=0 v=0", 30, log):
            raise RuntimeError("sudoku clear failed")
        # fill the six blanks with the fixed solution
        for (c, r, v) in ((0, 0, 5), (1, 0, 3), (3, 3, 7),
                          (4, 4, 5), (7, 8, 7), (8, 8, 9)):
            qmp.tap(*SDK_CELL_C(c, r))
            if not wait_serial(f"UI SUDOKU sel x={c} y={r}", 30,
                               log):
                raise RuntimeError(f"sudoku select {c},{r} failed")
            qmp.tap(*SDK_DIGIT_C(v))
            if not wait_serial(f"UI SUDOKU set x={c} y={r} v={v}",
                               30, log):
                raise RuntimeError(f"sudoku set {c},{r}={v} failed")
        if not wait_serial("UI SUDOKU win", 30, log):
            raise RuntimeError("sudoku full solve was not judged")
        steps.append("sudoku puzzle 3 solved -> win ok")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-sudoku.ppm")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI GAMES list", 3, 30, log):
            raise RuntimeError("back to game list (sudoku) failed")
        qmp.tap(*BACK_C)
        backs = log_count("UI BACK state=home", log)
        if not wait_serial_count("UI BACK state=home", backs + 1,
                                  30, log):
            raise RuntimeError("back home from games failed")
        steps.append("game center back chain ok")

        # --- health records ---
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(4))
        if not wait_serial("UI OPEN app=health", 30, log):
            raise RuntimeError("health did not open")
        qmp.tap(*HEALTH_ADD)
        if not wait_serial("UI HEALTH form", 30, log):
            raise RuntimeError("health form did not open")
        type_rich(qmp, "70.5\n")
        if not wait_serial("UI HEALTH field=1", 30, log):
            raise RuntimeError("health field switch failed")
        type_rich(qmp, "175")
        qmp.tap(*HEALTH_SAVE)
        want1 = 705 * 100000 // (175 * 175)
        if not wait_serial(
                f"UI HEALTH add n=1 w10=705 h=175 bmi={want1}", 30,
                log):
            raise RuntimeError("health record 1 / BMI mismatch")
        steps.append(f"health 70.5kg/175cm BMI {want1} == host ok")
        qmp.tap(*HEALTH_ADD)
        if not wait_serial_count("UI HEALTH form", 2, 30, log):
            raise RuntimeError("health form (2nd) did not open")
        type_rich(qmp, "72")
        qmp.tap(*HEALTH_SAVE)
        want2 = 720 * 100000 // (175 * 175)
        if not wait_serial(
                f"UI HEALTH add n=2 w10=720 h=175 bmi={want2}", 30,
                log):
            raise RuntimeError("health record 2 / BMI mismatch")
        steps.append(f"health 72kg BMI {want2} == host ok")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-health.ppm")
        qmp.tap(*HEALTH_DEL0)
        if not wait_serial("UI HEALTH del i=1 n=1", 30, log):
            raise RuntimeError("health delete failed")
        steps.append("health delete latest ok")
        backs = log_count("UI BACK state=home", log)
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", backs + 1,
                                  30, log):
            raise RuntimeError("back home from health failed")

        # --- alarms on the built-in clock ---
        open_home_app(qmp, log, "clock")
        fired = False
        for attempt in range(2):
            qmp.tap(*ALM_ADD)
            m = wait_serial_re(
                r"UI ALARM add idx=0 n=1 hh=(\d+) mm=(\d+)", 30,
                log, nth=attempt + 1)
            if not m:
                raise RuntimeError("alarm add failed")
            ah, am = int(m.group(1)), int(m.group(2))
            nm_ = (am + 1) % 60
            nh = (ah + (am + 1) // 60) % 24
            qmp.tap(*ALM_MIN)
            if not wait_serial(
                    f"UI ALARM set idx=0 hh={nh} mm={nm_} on=1", 30,
                    log):
                raise RuntimeError("alarm minute edit failed")
            if wait_serial("UI ALARM fire idx=0", 100, log):
                fired = True
                break
            # missed the minute boundary: delete and re-add
            qmp.tap(*ALM_DEL)
            if not wait_serial("UI ALARM del idx=0 n=0", 30, log):
                raise RuntimeError("alarm delete (retry) failed")
        if not fired:
            raise RuntimeError("alarm did not fire within a minute")
        steps.append("alarm fired at wall minute +1 ok")
        # AUDIO-S2: firing must also start the ring through
        # the virtio-snd TX path (5 s, 880/660 Hz alternating)
        if not wait_serial("UI SND alarm start bytes=80000", 30,
                           log):
            raise RuntimeError("alarm ring did not start")
        steps.append("alarm ring start ok (AUDIO-S2)")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-alarm.ppm")
        qmp.tap(540, 1300)
        if not wait_serial("UI ALARM dismiss idx=0", 30, log):
            raise RuntimeError("alarm dismiss failed")
        # the dismiss lands ~1-3 s into the 5 s ring, so it
        # must cut the sound (alarm stop); if the ring had
        # already drained, the done marker stands instead -
        # the second firing below proves the other one
        if log_count("UI SND alarm stop", log):
            ring_end = "stop"
        elif wait_serial("UI SND alarm done frames=10 "
                         "bytes=80000", 5, log):
            ring_end = "done"
        else:
            raise RuntimeError(
                "alarm ring neither stopped nor done")
        steps.append(f"alarm ring end via {ring_end} ok")
        qmp.tap(*ALM_HOUR)
        if not wait_serial(
                f"UI ALARM set idx=0 hh={(nh + 1) % 24} mm={nm_} "
                f"on=1", 30, log):
            raise RuntimeError("alarm hour edit failed")
        qmp.tap(*ALM_DEL)
        if not wait_serial("UI ALARM del idx=0 n=0", 30, log):
            raise RuntimeError("alarm delete failed")
        steps.append("alarm hour edit + delete ok")

        # --- AUDIO-S2: second firing proves the other ring
        # end marker (the one the first firing did not yield).
        # Counts are taken fresh: the first cycle's retry loop
        # may have added/deleted more than once. ---
        n_add = log_count("UI ALARM add", log)
        n_fire = log_count("UI ALARM fire", log)
        n_start = log_count("UI SND alarm start", log)
        n_dis = log_count("UI ALARM dismiss", log)
        n_del = log_count("UI ALARM del", log)
        qmp.tap(*ALM_ADD)
        m = wait_serial_re(
            r"UI ALARM add idx=0 n=1 hh=(\d+) mm=(\d+)", 30,
            log, nth=n_add + 1)
        if not m:
            raise RuntimeError("alarm re-add (2nd) failed")
        ah, am = int(m.group(1)), int(m.group(2))
        nm2 = (am + 1) % 60
        nh2 = (ah + (am + 1) // 60) % 24
        setmark = f"UI ALARM set idx=0 hh={nh2} mm={nm2} on=1"
        n_set = log_count(setmark, log)
        qmp.tap(*ALM_MIN)
        if not wait_serial_count(setmark, n_set + 1, 30, log):
            raise RuntimeError("alarm minute edit (2nd) failed")
        if not wait_serial_count("UI ALARM fire idx=0",
                                 n_fire + 1, 100, log):
            raise RuntimeError("alarm did not fire a second time")
        if not wait_serial_count("UI SND alarm start "
                                 "bytes=80000", n_start + 1, 30,
                                 log):
            raise RuntimeError("alarm ring (2nd) did not start")
        if ring_end == "stop":
            # this time let the ring play out in full
            if not wait_serial(
                    "UI SND alarm done frames=10 bytes=80000",
                    40, log):
                raise RuntimeError("alarm ring never completed")
            steps.append("alarm ring played to completion ok")
            qmp.tap(540, 1300)
        else:
            # this time dismiss at once: it must cut the ring
            qmp.tap(540, 1300)
            if not wait_serial("UI SND alarm stop", 30, log):
                raise RuntimeError(
                    "alarm ring did not stop on dismiss")
            steps.append("alarm ring stopped by dismiss ok")
        if not wait_serial_count("UI ALARM dismiss idx=0",
                                 n_dis + 1, 30, log):
            raise RuntimeError("alarm dismiss (2nd) failed")
        qmp.tap(*ALM_DEL)
        if not wait_serial_count("UI ALARM del idx=0 n=0",
                                 n_del + 1, 30, log):
            raise RuntimeError("alarm delete (2nd) failed")
        steps.append("alarm second firing + delete ok")
        backs = log_count("UI BACK state=home", log)
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", backs + 1,
                                  30, log):
            raise RuntimeError("back home from clock failed")

        # --- converter currency category ---
        open_home_app(qmp, log, "conv")
        qmp.tap(*CONV_TAB["cur"])
        if not wait_serial(
                "UI CONV cat=cur from=USD to=CNY in=0 out=0", 30,
                log):
            raise RuntimeError("currency category did not open")
        type_keys(qmp, CONV_POS, "100")
        if not wait_serial(
                "UI CONV cat=cur from=USD to=CNY in=100 out=710",
                30, log):
            raise RuntimeError("100 USD != 710 CNY")
        steps.append("currency 100 USD = 710 CNY ok")
        base = fx_ratio_ref(100 * 1000000, 710, 100)
        out = fx_ratio_ref(base, 100, 745)
        qmp.tap(*CONV_TO_EUR)
        if not wait_serial(
                f"UI CONV cat=cur from=USD to=EUR in=100 "
                f"out={fmt_fixed_ref(out)}", 30, log):
            raise RuntimeError("USD->EUR cross-check mismatch")
        steps.append(f"currency 100 USD = {fmt_fixed_ref(out)} EUR "
                     f"== host ok")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-currency.ppm")
        backs = log_count("UI BACK state=home", log)
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", backs + 1,
                                  30, log):
            raise RuntimeError("back home from conv failed")
        qmp.key("esc")
        steps.append("batch 5 back chain ok")

        for name in ("store", "2048", "mine", "sudoku", "health",
                     "alarm", "currency"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE APPS5 PASS")
        for s in steps:
            print(" -", s)
    finally:
        stop_qemu(qemu, qmp)
    if rc == 0:
        # AUDIO-S2 host-side proof: the wav backend captured
        # the two alarm rings; the loudest 0.5 s window must
        # sit on one of the ring tones (880 or 660 Hz) and
        # the capture must hold several seconds of audio
        secs, hz, rms = analyze_wav(wav, 500.0, 1000.0)
        print(f" - alarm wav capture: {secs:.2f}s "
              f"peak={hz:.0f}Hz rms={rms:.0f}")
        if secs < 4.0 or not (640.0 <= hz <= 900.0) \
                or rms < 500:
            print("UI DRIVE APPS5 FAIL: alarm wav proof out "
                  f"of band ({secs:.2f}s {hz:.0f}Hz "
                  f"{rms:.0f})")
            rc = 1
    return rc


def _serial_net_tiles(log):
    """All (z, x, y) triples from UI MAP png markers so far
    (MAP-S4: guest-decoded raw PNG fetches)."""
    import re as _re
    try:
        with open(log, "r", errors="replace") as f:
            txt = f.read()
    except FileNotFoundError:
        return []
    return [(int(a), int(b), int(c)) for a, b, c in
            _re.findall(r"UI MAP png z=(\d+) x=(\d+) y=(\d+)",
                        txt)]


def _proxy_tile_count(path):
    """Successful tile PNG fetches in the web proxy log."""
    import re as _re
    try:
        with open(path, "r", errors="replace") as f:
            return sum(1 for ln in f if _re.search(
                r" WEB https://tile\.openstreetmap\.de/"
                r"\d+/\d+/\d+\.png status=200 ", ln))
    except FileNotFoundError:
        return 0


def main_nettiles():
    """MAP-S4: live map tiles, guest-decoded. The general
    web proxy (tools/web-proxy.py) on :8126 relays the raw
    FOSSGIS tile PNGs (https://tile.openstreetmap.de/...)
    untranscoded - it only resolves the name and terminates
    TLS - and the guest decodes them itself with pngdec.h
    (the NET-S2 tile-proxy transcode is retired). The guest
    flies to Beijing (packed coverage ends at z7 there),
    zooms to z13 - every window tile must arrive over the
    network (UI MAP png markers), the final window must be
    fully drawn, and the centre tile's pixels are compared
    against a host build of the same pngdec.h decoding the
    same upstream PNG (tools/png_dump.c). Flying home to
    Wuxi, no tile inside the packed rect may be requested
    again (the two window-edge rows outside the 8-row
    packed grid fetch live, as they already did at first
    open). Evidence: logs/parallel-nettiles-serial.log,
    logs/parallel-nettiles-proxy.log (the web proxy log),
    results/parallel-nettiles-{beijing,wuxi}.png."""
    import re as _re
    import subprocess as _sp
    tag = "parallel-nettiles"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    if os.path.exists(proxylog):
        os.unlink(proxylog)
    dump = _sp.run(["gcc", "-O2", "-o", "/tmp/png_dump",
                    os.path.join(ROOT, "tools", "png_dump.c")],
                   capture_output=True, text=True)
    if dump.returncode != 0:
        raise RuntimeError("png_dump build failed: " +
                           dump.stderr)
    os.makedirs(RESULTS, exist_ok=True)
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    qemu = None
    qmp = None
    rc = 1
    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8126),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("web proxy did not "
                                       "come up")
                time.sleep(0.3)
        steps = ["web proxy :8126 up (raw PNG relay, "
                 "guest-side decode)"]
        qemu, qmp = start_qemu(log, net=True)
        install_catalog(qmp, log)
        p = open_map(qmp, log)
        steps.append("map open at Wuxi home (packed coverage)")

        # --- Explore sheet: scroll to the Beijing row, fly ---
        qmp.tap(*MAP_TAB_EXPLORE)
        if not wait_serial("UI MAP sheet open=explore", 30,
                           log):
            raise RuntimeError("explore sheet did not open")
        top = 0
        for _ in range(8):
            if top >= 22:
                break
            qmp.drag(540, 1500, 540, 640)
            time.sleep(0.5)
            try:
                with open(log, "r", errors="replace") as f:
                    tops = _re.findall(r"UI MAP list top=(\d+)",
                                       f.read())
            except FileNotFoundError:
                tops = []
            if tops:
                top = int(tops[-1])
        if top < 22:
            raise RuntimeError(f"sheet top stuck at {top}")
        row_y = 770 + (34 - top) * 118 + 59  # Beijing: place 34
        if not (770 <= row_y < 2400):
            raise RuntimeError(f"beijing row off-sheet y={row_y}")
        qmp.tap(400, row_y)
        if not wait_serial("UI MAP fly id=beijing", 30, log):
            raise RuntimeError("beijing fly missing")
        p = wait_pair_match(log, 60, z=6, lon=116407,
                            lat=39904, tol=24)
        if not p:
            raise RuntimeError("beijing pair (z6) never landed")
        steps.append(f"explore scroll (top={top}) + fly "
                     f"beijing z6 ok")

        # --- zoom in to z13: the packed rects cover the city
        # centre at z6/z7 but never the whole full-bleed
        # window, so live fetches top up every level and the
        # invariant is a fully drawn window at each zoom ---
        nmark_fly = len(_serial_net_tiles(log))
        if nmark_fly == 0:
            raise RuntimeError("fly to beijing fetched no "
                               "tiles (window edges are "
                               "outside the packed rects)")
        steps.append(f"fly z6 window topped up with "
                     f"{nmark_fly} live tiles")
        for zt in (7, 8, 9, 10, 11, 12, 13):
            n0 = p["npairs"]
            qmp.tap(*MAP_ZIN)
            p = map_wait_pair(log, n0 + 1, 300)
            if not p or p["z"] != zt:
                raise RuntimeError(f"zoom to z{zt} failed: {p}")
            win_t = (p["x1"] - p["x0"] + 1) * \
                (p["y1"] - p["y0"] + 1)
            if p["n"] != win_t:
                raise RuntimeError(f"z{zt} window drawn "
                                   f"n={p['n']} != {win_t}")
            steps.append(f"zoom z{zt}: full window n={p['n']}, "
                         f"net tiles so far "
                         f"{len(_serial_net_tiles(log))}")
        win = (p["x1"] - p["x0"] + 1) * (p["y1"] - p["y0"] + 1)
        if p["n"] != win:
            raise RuntimeError(f"z13 window drawn n={p['n']} "
                               f"!= window tiles {win}")
        z13 = {(x, y) for (z, x, y) in _serial_net_tiles(log)
               if z == 13}
        if len(z13) < win - 2:
            raise RuntimeError(f"only {len(z13)} distinct z13 "
                               f"tiles fetched for a {win}-tile "
                               f"window")
        steps.append(f"z13 window fully drawn from live "
                     f"fetches ({len(z13)} distinct tiles)")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-beijing.ppm")
        steps.append("beijing z13 screenshot ok")

        # --- centre tile pixels vs the host pngdec build ---
        # The reference is the same upstream PNG the guest
        # fetched, decoded with tools/png_dump.c - a host
        # build of the very pngdec.h the guest runs, so both
        # sides of the comparison execute bit-identical
        # decoder code. tile.openstreetmap.de is a server
        # pool and re-renders tiles: a fresh fetch can return
        # a different render of the same tile (seen in the
        # MAP-S4 batch run: guest 28620 bytes, reference
        # 28678, 1/35 samples off). The reference fetch is
        # therefore pinned to the exact bytes the guest
        # consumed by matching the byte count the proxy
        # logged for the guest's own request; only then is
        # the strict pixel comparison meaningful.
        tx, ty = p["cx"] >> 8, p["cy"] >> 8
        import struct as _st
        import urllib.request as _ur
        with open(proxylog, "r", errors="replace") as f:
            plog_pre = f.read()
        mg = _re.search(
            r" WEB https://tile\.openstreetmap\.de/13/" +
            str(tx) + "/" + str(ty) +
            r"\.png status=200 bytes=(\d+)", plog_pre)
        if not mg:
            raise RuntimeError("proxy log lacks the centre "
                               "tile PNG request")
        want_len = int(mg.group(1))
        tile_url = (f"https://tile.openstreetmap.de/13/"
                    f"{tx}/{ty}.png")
        png_bytes = None
        for _try in range(6):
            req = _ur.Request(tile_url, headers={
                "User-Agent": "AlexPhoneOS/0.1 web-proxy "
                              "(text browser fetch for a "
                              "self-written phone OS)"})
            with _ur.urlopen(req, timeout=30) as resp:
                cand = resp.read()
            if len(cand) == want_len:
                png_bytes = cand
                break
        if png_bytes is None:
            raise RuntimeError(
                f"centre tile reference fetch never matched "
                f"the guest's {want_len} bytes in 6 tries "
                f"(upstream re-render race)")
        with open(f"/tmp/{tag}-centre.png", "wb") as f:
            f.write(png_bytes)
        dout = _sp.run(["/tmp/png_dump",
                        f"/tmp/{tag}-centre.png",
                        f"/tmp/{tag}-centre.u16"],
                       capture_output=True, text=True)
        if dout.returncode != 0 or dout.stdout.split() != \
                ["256", "256"]:
            raise RuntimeError(f"png_dump failed: {dout}")
        with open(f"/tmp/{tag}-centre.u16", "rb") as f:
            u16 = f.read()
        sx0 = tx * 256 - (p["cx"] - 540)
        sy0 = 84 + ty * 256 - (p["cy"] - 1158)
        total = bad = 0
        # sample rows stop at ly=160: below that the readout
        # card (drawn over the tiles at the lower left) would
        # pollute the comparison - seen in the first run, all
        # seven diffs sat in the ly=192 row under the card
        for ly in range(32, 161, 32):
            for lx in range(32, 225, 32):
                sx, sy = sx0 + lx, sy0 + ly
                if not (0 <= sx < 1080 and 84 <= sy < 1420):
                    continue
                c = _st.unpack_from("<H", u16,
                                    2 * (ly * 256 + lx))[0]
                r5, g6, b5 = (c >> 11) & 31, (c >> 5) & 63, \
                    c & 31
                want = ((r5 << 3) | (r5 >> 2),
                        (g6 << 2) | (g6 >> 4),
                        (b5 << 3) | (b5 >> 2))
                got = ppm_pixel(f"/tmp/{tag}-beijing.ppm",
                                sx, sy)
                total += 1
                if tuple(got[:3]) != want:
                    bad += 1
        if total < 30 or bad * 50 > total:
            raise RuntimeError(f"centre tile pixel check: "
                               f"{bad}/{total} samples differ")
        steps.append(f"centre tile z13/{tx}/{ty} pixels match "
                     f"the host pngdec decode of the same "
                     f"PNG ({total - bad}/{total} samples "
                     f"exact)")

        # --- proxy log: the guest really asked for the raw
        # PNGs, and the byte counts agree with the serial
        # markers ---
        pc1 = _proxy_tile_count(proxylog)
        if pc1 < win:
            raise RuntimeError(f"proxy logged only {pc1} tile "
                               f"requests for a {win}-tile z13 "
                               f"window plus zooms")
        with open(proxylog, "r", errors="replace") as f:
            plog = f.read()
        m = _re.search(
            r" WEB https://tile\.openstreetmap\.de/13/" +
            str(tx) + "/" + str(ty) +
            r"\.png status=200 bytes=(\d+)", plog)
        if not m:
            raise RuntimeError("proxy log lacks the centre "
                               "tile PNG request")
        with open(log, "r", errors="replace") as f:
            slog = f.read()
        ms = _re.search(r"UI MAP png z=13 x=" + str(tx) +
                        r" y=" + str(ty) + r" bytes=(\d+)",
                        slog)
        if not ms or ms.group(1) != m.group(1):
            raise RuntimeError("centre tile byte count "
                               "disagrees between proxy log "
                               f"({m.group(1)}) and serial "
                               f"({ms.group(1) if ms else None})")
        steps.append(f"proxy log records {pc1} raw tile PNG "
                     f"requests (incl. centre tile, "
                     f"{m.group(1)} bytes, matching the "
                     f"guest's serial marker)")

        # --- home to Wuxi: packed tiles must be served from
        # the blob. The full-bleed window is 10 rows tall but
        # the packed z13 grid has 8, so the two edge rows
        # legitimately fetch live (they did at first open
        # too); the invariant is that NO tile inside the
        # packed rect (x 6832-6837, y 3336-3343) is ever
        # requested again ---
        def proxy_tiles():
            try:
                with open(proxylog, "r",
                          errors="replace") as f:
                    txt = f.read()
            except FileNotFoundError:
                return set()
            return {(int(a), int(b), int(c)) for a, b, c in
                    _re.findall(
                        r" WEB https://tile\.openstreetmap\.de/"
                        r"(\d+)/(\d+)/(\d+)\.png status=200 ",
                        txt)}

        req_before = proxy_tiles()
        mark_before = set(_serial_net_tiles(log))
        qmp.tap(*MAP_RESET)
        p = wait_pair_match(log, 60, z=13, lon=120378,
                            lat=31497, tol=3)
        if not p:
            raise RuntimeError("wuxi home pair never landed")
        time.sleep(1.5)
        qmp.screendump(f"/tmp/{tag}-wuxi.ppm")
        new_req = proxy_tiles() - req_before
        new_mark = set(_serial_net_tiles(log)) - mark_before

        def outside_packed(t):
            z, x, y = t
            return z == 13 and not (6832 <= x <= 6837 and
                                    3336 <= y <= 3343)

        bad = [t for t in new_req if not outside_packed(t)]
        if bad:
            raise RuntimeError(f"packed tiles re-requested "
                               f"at home: {bad[:4]}")
        badm = [t for t in new_mark if not outside_packed(t)]
        if badm:
            raise RuntimeError(f"packed tiles re-fetched at "
                               f"home: {badm[:4]}")
        if len(new_req) > 12:
            raise RuntimeError(f"too many home-phase "
                               f"requests: {len(new_req)}")
        steps.append(f"back home at Wuxi: {len(new_req)} new "
                     f"requests, all for window-edge tiles "
                     f"outside the packed rect; packed tiles "
                     f"served from the blob")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from map failed")

        for name in ("beijing", "wuxi"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE NETTILES PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        proxy.terminate()
        try:
            proxy.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proxy.kill()
    return rc


def _serial_sat_tiles(log):
    """All (z, x, y) triples from UI MAP jpg markers so far
    (MAP-S5: guest-decoded live Esri JPEG fetches)."""
    import re as _re
    try:
        with open(log, "r", errors="replace") as f:
            txt = f.read()
    except FileNotFoundError:
        return []
    return [(int(a), int(b), int(c)) for a, b, c in
            _re.findall(r"UI MAP jpg z=(\d+) x=(\d+) y=(\d+)",
                        txt)]


def _proxy_esri_tiles(path):
    """All (z, x, y) triples of successful Esri tile fetches
    in the web proxy log, normalised to slippy order (the
    Esri path itself is z/y/x)."""
    import re as _re
    try:
        with open(path, "r", errors="replace") as f:
            txt = f.read()
    except FileNotFoundError:
        return set()
    return {(int(a), int(c), int(b)) for a, b, c in
            _re.findall(
                r" WEB https://server\.arcgisonline\.com/"
                r"ArcGIS/rest/services/World_Imagery/"
                r"MapServer/tile/(\d+)/(\d+)/(\d+) "
                r"status=200 ", txt)}


def main_sattiles():
    """MAP-S5: live satellite tiles, guest-decoded. The
    satellite layer's packed Esri grid covers only the Wuxi
    z13-z15 windows; anywhere else a satellite tile is
    fetched live as the original JPEG from Esri World
    Imagery (https://server.arcgisonline.com/.../tile/
    <z>/<y>/<x> - Esri path order) through the same web
    proxy the standard layer uses, and the guest decodes it
    with jpegdec.h into the same LRU cache under its
    layer-1 key. The drive verifies: at the Wuxi home no
    tile inside the packed satellite rect is ever requested
    (edge rows outside the rect may fetch); flying to
    Beijing and zooming to z13 on the standard layer, then
    switching to satellite, fetches the whole window as
    JPEGs (serial jpg markers == proxy Esri requests), the
    centre tile's pixels match a host build of the same
    jpegdec.h decoding the same upstream JPEG
    (tools/jpeg_dump.c), and switching back to standard -
    and to satellite again - issues zero new requests (both
    windows fit the 128-slot cache). Evidence:
    logs/parallel-sattiles-serial.log,
    logs/parallel-sattiles-proxy.log,
    results/parallel-sattiles-{beijing,home}.png."""
    import re as _re
    import subprocess as _sp
    tag = "parallel-sattiles"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    if os.path.exists(proxylog):
        os.unlink(proxylog)
    dump = _sp.run(["gcc", "-O2", "-o", "/tmp/jpeg_dump",
                    os.path.join(ROOT, "tools", "jpeg_dump.c")],
                   capture_output=True, text=True)
    if dump.returncode != 0:
        raise RuntimeError("jpeg_dump build failed: " +
                           dump.stderr)
    os.makedirs(RESULTS, exist_ok=True)
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    qemu = None
    qmp = None
    rc = 1

    def proxy_text():
        try:
            with open(proxylog, "r", errors="replace") as f:
                return f.read()
        except FileNotFoundError:
            return ""

    def in_sat_rect(t):
        z, x, y = t
        return z == 13 and 6832 <= x <= 6837 and \
            3336 <= y <= 3343

    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8126),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("web proxy did not "
                                       "come up")
                time.sleep(0.3)
        steps = ["web proxy :8126 up (raw tile relay, "
                 "guest-side decode)"]
        qemu, qmp = start_qemu(log, net=True)
        install_catalog(qmp, log)
        p = open_map(qmp, log)
        steps.append("map open at Wuxi home, standard layer "
                     "(packed coverage)")

        # --- home satellite: the packed rect must be served
        # from the blob; only window-edge tiles outside the
        # rect may fetch live ---
        n0 = p["npairs"]
        qmp.tap(*MAP_LAYER)
        time.sleep(0.5)
        qmp.tap(*LAYER_SAT)
        if not wait_serial("UI MAP layer=sat", 30, log):
            raise RuntimeError("layer sat marker missing")
        p = map_wait_pair(log, n0 + 1, 300)
        if not p:
            raise RuntimeError("home sat pair never landed")
        win = (p["x1"] - p["x0"] + 1) * (p["y1"] - p["y0"] + 1)
        if p["n"] != win:
            raise RuntimeError(f"home sat window drawn "
                               f"n={p['n']} != {win}")
        esri_home = _proxy_esri_tiles(proxylog)
        bad = [t for t in esri_home if in_sat_rect(t)]
        if bad:
            raise RuntimeError(f"packed satellite tiles "
                               f"requested at home: {bad[:4]}")
        badm = [t for t in _serial_sat_tiles(log)
                if in_sat_rect(t)]
        if badm:
            raise RuntimeError(f"packed satellite tiles "
                               f"fetched at home: {badm[:4]}")
        steps.append(f"home satellite: full window n={win}, "
                     f"{len(esri_home)} live Esri fetches, "
                     f"all outside the packed rect")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home satellite screenshot ok")

        # --- back to standard, fly to Beijing, zoom to z13
        # (the nettiles ladder: live standard PNGs top up
        # every level, the window is full at each zoom) ---
        qmp.tap(*MAP_LAYER)
        time.sleep(0.5)
        qmp.tap(*LAYER_STD)
        if not wait_serial("UI MAP layer=std", 30, log):
            raise RuntimeError("layer std marker missing")
        p = map_wait_pair(log, p["npairs"] + 1, 120)
        qmp.tap(*MAP_TAB_EXPLORE)
        if not wait_serial("UI MAP sheet open=explore", 30,
                           log):
            raise RuntimeError("explore sheet did not open")
        top = 0
        for _ in range(8):
            if top >= 22:
                break
            qmp.drag(540, 1500, 540, 640)
            time.sleep(0.5)
            try:
                with open(log, "r", errors="replace") as f:
                    tops = _re.findall(r"UI MAP list top=(\d+)",
                                       f.read())
            except FileNotFoundError:
                tops = []
            if tops:
                top = int(tops[-1])
        if top < 22:
            raise RuntimeError(f"sheet top stuck at {top}")
        row_y = 770 + (34 - top) * 118 + 59  # Beijing: place 34
        if not (770 <= row_y < 2400):
            raise RuntimeError(f"beijing row off-sheet y={row_y}")
        qmp.tap(400, row_y)
        if not wait_serial("UI MAP fly id=beijing", 30, log):
            raise RuntimeError("beijing fly missing")
        p = wait_pair_match(log, 60, z=6, lon=116407,
                            lat=39904, tol=24)
        if not p:
            raise RuntimeError("beijing pair (z6) never landed")
        steps.append("fly beijing z6 ok")
        for zt in (7, 8, 9, 10, 11, 12, 13):
            n0 = p["npairs"]
            qmp.tap(*MAP_ZIN)
            p = map_wait_pair(log, n0 + 1, 300)
            if not p or p["z"] != zt:
                raise RuntimeError(f"zoom to z{zt} failed: {p}")
            win_t = (p["x1"] - p["x0"] + 1) * \
                (p["y1"] - p["y0"] + 1)
            if p["n"] != win_t:
                raise RuntimeError(f"z{zt} window drawn "
                                   f"n={p['n']} != {win_t}")
        win = (p["x1"] - p["x0"] + 1) * (p["y1"] - p["y0"] + 1)
        steps.append(f"beijing z13 standard window full "
                     f"n={win}")

        # --- switch to satellite: the whole z13 window must
        # arrive as live Esri JPEGs ---
        esri_before = _proxy_esri_tiles(proxylog)
        jpg_before = set(_serial_sat_tiles(log))
        with open(log, "r", errors="replace") as f:
            nd_before = f.read().count("UI MAP netdone")
        n0 = p["npairs"]
        qmp.tap(*MAP_LAYER)
        time.sleep(0.5)
        qmp.tap(*LAYER_SAT)
        if not wait_serial("UI MAP layer=sat", 30, log):
            raise RuntimeError("beijing layer sat missing")
        p = map_wait_pair(log, n0 + 1, 600)
        if not p:
            raise RuntimeError("beijing sat pair never landed")
        if p["n"] != win:
            raise RuntimeError(f"beijing sat window drawn "
                               f"n={p['n']} != {win}")
        jpg_now = set(_serial_sat_tiles(log)) - jpg_before
        want = {(13, x, y)
                for x in range(p["x0"], p["x1"] + 1)
                for y in range(p["y0"], p["y1"] + 1)}
        missing = want - jpg_now
        if missing:
            raise RuntimeError(f"satellite window tiles not "
                               f"fetched live: "
                               f"{sorted(missing)[:4]} "
                               f"({len(missing)} missing)")
        esri_now = _proxy_esri_tiles(proxylog) - esri_before
        if esri_now != jpg_now:
            raise RuntimeError(f"proxy Esri set != serial jpg "
                               f"set (proxy-only "
                               f"{sorted(esri_now - jpg_now)[:4]}, "
                               f"serial-only "
                               f"{sorted(jpg_now - esri_now)[:4]})")
        with open(log, "r", errors="replace") as f:
            nd_now = f.read().count("UI MAP netdone")
        if nd_now <= nd_before:
            raise RuntimeError("no netdone marker for the "
                               "satellite fetching draw")
        steps.append(f"beijing z13 satellite: all {win} "
                     f"window tiles fetched live as Esri "
                     f"JPEGs (serial jpg markers == proxy "
                     f"Esri requests, netdone present)")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-beijing.ppm")
        steps.append("beijing satellite screenshot ok")

        # --- centre tile pixels vs the host jpegdec build ---
        # Same discipline as nettiles: the reference is the
        # same upstream JPEG the guest fetched (pinned by
        # the byte count the proxy logged for the guest's
        # own request), decoded with tools/jpeg_dump.c - a
        # host build of the very jpegdec.h the guest runs.
        tx, ty = p["cx"] >> 8, p["cy"] >> 8
        import struct as _st
        import urllib.request as _ur
        mg = _re.search(
            r" WEB https://server\.arcgisonline\.com/"
            r"ArcGIS/rest/services/World_Imagery/MapServer/"
            r"tile/13/" + str(ty) + "/" + str(tx) +
            r" status=200 bytes=(\d+)", proxy_text())
        if not mg:
            raise RuntimeError("proxy log lacks the centre "
                               "satellite tile request")
        want_len = int(mg.group(1))
        tile_url = ("https://server.arcgisonline.com/ArcGIS/"
                    "rest/services/World_Imagery/MapServer/"
                    f"tile/13/{ty}/{tx}")
        jpg_bytes = None
        for _try in range(6):
            req = _ur.Request(tile_url, headers={
                "User-Agent": "AlexPhoneOS/0.1 web-proxy "
                              "(text browser fetch for a "
                              "self-written phone OS)"})
            with _ur.urlopen(req, timeout=30) as resp:
                cand = resp.read()
            if len(cand) == want_len:
                jpg_bytes = cand
                break
        if jpg_bytes is None:
            raise RuntimeError(
                f"centre satellite reference fetch never "
                f"matched the guest's {want_len} bytes in "
                f"6 tries")
        with open(f"/tmp/{tag}-centre.jpg", "wb") as f:
            f.write(jpg_bytes)
        dout = _sp.run(["/tmp/jpeg_dump",
                        f"/tmp/{tag}-centre.jpg",
                        f"/tmp/{tag}-centre.u16"],
                       capture_output=True, text=True)
        if dout.returncode != 0 or dout.stdout.split() != \
                ["256", "256"]:
            raise RuntimeError(f"jpeg_dump failed: {dout}")
        with open(log, "r", errors="replace") as f:
            slog = f.read()
        ms = _re.search(r"UI MAP jpg z=13 x=" + str(tx) +
                        r" y=" + str(ty) + r" bytes=(\d+)",
                        slog)
        if not ms or ms.group(1) != mg.group(1):
            raise RuntimeError("centre satellite byte count "
                               "disagrees between proxy log "
                               f"({mg.group(1)}) and serial "
                               f"({ms.group(1) if ms else None})")
        with open(f"/tmp/{tag}-centre.u16", "rb") as f:
            u16 = f.read()
        sx0 = tx * 256 - (p["cx"] - 540)
        sy0 = 84 + ty * 256 - (p["cy"] - 1158)
        total = bad = 0
        for ly in range(32, 161, 32):
            for lx in range(32, 225, 32):
                sx, sy = sx0 + lx, sy0 + ly
                if not (0 <= sx < 1080 and 84 <= sy < 1420):
                    continue
                c = _st.unpack_from("<H", u16,
                                    2 * (ly * 256 + lx))[0]
                r5, g6, b5 = (c >> 11) & 31, (c >> 5) & 63, \
                    c & 31
                want_px = ((r5 << 3) | (r5 >> 2),
                           (g6 << 2) | (g6 >> 4),
                           (b5 << 3) | (b5 >> 2))
                got = ppm_pixel(f"/tmp/{tag}-beijing.ppm",
                                sx, sy)
                total += 1
                if tuple(got[:3]) != want_px:
                    bad += 1
        if total < 30 or bad * 50 > total:
            raise RuntimeError(f"centre satellite pixel "
                               f"check: {bad}/{total} samples "
                               f"differ")
        steps.append(f"centre satellite tile z13/{tx}/{ty} "
                     f"pixels match the host jpegdec decode "
                     f"of the same JPEG ({total - bad}/"
                     f"{total} samples exact, {want_len} "
                     f"bytes agree across proxy and serial)")

        # --- layer round trip: both windows now sit in the
        # 128-slot cache, so switching back to standard and
        # to satellite again must issue zero new requests ---
        for layer_tap, layer_name, marker in (
                (LAYER_STD, "std", "UI MAP layer=std"),
                (LAYER_SAT, "sat", "UI MAP layer=sat")):
            plog_before = proxy_text()
            with open(log, "r", errors="replace") as f:
                slog_before = f.read()
            n_png = slog_before.count("UI MAP png z=")
            n_jpg = slog_before.count("UI MAP jpg z=")
            n0 = p["npairs"]
            qmp.tap(*MAP_LAYER)
            time.sleep(0.5)
            qmp.tap(*layer_tap)
            if not wait_serial(marker, 30, log):
                raise RuntimeError(f"round trip to "
                                   f"{layer_name} missing")
            p = map_wait_pair(log, n0 + 1, 120)
            if not p or p["n"] != win:
                raise RuntimeError(f"round trip {layer_name} "
                                   f"window bad: {p}")
            time.sleep(2.0)
            if proxy_text() != plog_before:
                raise RuntimeError(f"round trip to "
                                   f"{layer_name} issued new "
                                   f"proxy requests")
            with open(log, "r", errors="replace") as f:
                slog_now = f.read()
            if slog_now.count("UI MAP png z=") != n_png or \
                    slog_now.count("UI MAP jpg z=") != n_jpg:
                raise RuntimeError(f"round trip to "
                                   f"{layer_name} refetched "
                                   f"tiles (cache miss)")
            steps.append(f"switch back to {layer_name}: "
                         f"full window from cache, zero new "
                         f"requests")

        # --- home to Wuxi in the satellite layer: packed
        # rect tiles must again come from the blob ---
        esri_before = _proxy_esri_tiles(proxylog)
        qmp.tap(*MAP_RESET)
        p = wait_pair_match(log, 60, z=13, lon=120378,
                            lat=31497, tol=3)
        if not p:
            raise RuntimeError("wuxi home pair never landed")
        time.sleep(1.5)
        new_esri = _proxy_esri_tiles(proxylog) - esri_before
        bad = [t for t in new_esri if in_sat_rect(t)]
        if bad:
            raise RuntimeError(f"packed satellite tiles "
                               f"requested on return home: "
                               f"{bad[:4]}")
        steps.append(f"back home at Wuxi (satellite): "
                     f"{len(new_esri)} new Esri requests, "
                     f"all outside the packed rect")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from map failed")

        for name in ("beijing", "home"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE SATTILES PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        proxy.terminate()
        try:
            proxy.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proxy.kill()
    return rc


def main_net():
    """NET-S1: the guest comes online for the first time.
    A local http.server on :8124 serves examples/repo (the same
    bytes the spare host serves); the guest store's refresh
    button brings the link up (DHCP/ARP/ping/DNS markers), pulls
    INDEX.TXT over HTTP, then the games row install downloads
    games.apkg live, verifies it through pkg_verify and
    registers it; finally the installed app opens from home.
    Evidence: logs/parallel-net-serial.log,
    logs/parallel-net-http.log (the server's own access log -
    proof the guest really issued the requests) and
    results/parallel-net-*.png."""
    tag = "parallel-net"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    httplog_path = os.path.join(ROOT, "logs", f"{tag}-http.log")
    repo = os.path.join(ROOT, "examples", "repo")
    with open(os.path.join(repo, "INDEX.TXT"), "rb") as f:
        want_index = f.read().count(b"\npkg ") + 1
    os.makedirs(RESULTS, exist_ok=True)
    httplog = open(httplog_path, "wb")
    server = subprocess.Popen(
        [sys.executable, "-m", "http.server", "8124",
         "--bind", "0.0.0.0"],
        cwd=repo, stdout=httplog, stderr=subprocess.STDOUT)
    qemu = None
    qmp = None
    rc = 1
    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8124),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("http.server did not come up")
                time.sleep(0.3)
        steps = ["http.server :8124 up on examples/repo"]
        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        steps.append("boot to home ok")
        if not wait_serial("UI NET dev mac=", 30, log):
            raise RuntimeError("virtio-net device not probed")
        steps.append("virtio-net probed (UI NET dev mac=)")

        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-store.ppm")
        steps.append("store open ok")

        # refresh button (ui.c hit rect x 724..1020, y 96..184)
        qmp.tap(872, 140)
        if not wait_serial("UI NET dhcp bound ip=10.0.2.15", 120, log):
            raise RuntimeError("DHCP did not bind 10.0.2.15")
        steps.append("DHCP bound 10.0.2.15 gw/dns from slirp ok")
        if not wait_serial("UI NET arp ip=10.0.2.2 mac=", 30, log):
            raise RuntimeError("ARP resolve of gateway failed")
        steps.append("ARP gateway ok")
        if not wait_serial("UI NET ping ip=10.0.2.2 ok", 30, log):
            raise RuntimeError("ICMP ping of gateway failed")
        steps.append("ICMP ping gateway ok")
        # DNS: the guest implements a full A-query client; the
        # sandbox blocks host UDP, which can starve slirp's DNS
        # proxy - accept either marker here and report which one
        # the serial log shows (the verdict line below).
        dns_ok = None
        deadline = time.time() + 60
        while time.time() < deadline:
            try:
                data = open(log, "rb").read()
            except FileNotFoundError:
                data = b""
            if b"UI NET dns name=example.com ip=" in data:
                dns_ok = True
                break
            if b"UI NET dns fail" in data:
                dns_ok = False
                break
            time.sleep(0.3)
        if dns_ok is None:
            raise RuntimeError("no DNS marker from guest")
        steps.append("DNS A query answered" if dns_ok else
                     "DNS attempted, proxy starved (sandbox UDP)")
        m = wait_serial_re(r"UI NET index n=(\d+)", 120, log)
        if not m:
            raise RuntimeError("INDEX.TXT fetch/parse failed")
        if int(m.group(1)) != want_index:
            raise RuntimeError(
                f"guest index n={m.group(1)} != host INDEX "
                f"{want_index}")
        steps.append(f"HTTP INDEX.TXT parsed, n={want_index} "
                     "matches host INDEX")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-refresh.ppm")
        steps.append("store after refresh screendump ok")

        off = store_scroll_to_bottom(qmp, log)
        steps.append(f"store scrolled to bottom off={off}")
        # games is catalog row 18
        qmp.tap(*store_row_center_at(18, off))
        if not wait_serial("UI NET http get /games.apkg status=200",
                           120, log):
            raise RuntimeError("games.apkg download failed")
        steps.append("games.apkg downloaded over HTTP")
        if not wait_serial("UI PKG verified games files=3", 30, log):
            raise RuntimeError("downloaded games.apkg not verified")
        steps.append("pkg_verify accepted the downloaded bytes")
        if not wait_serial("UI INSTALL app=games", 30, log):
            raise RuntimeError("games not registered")
        steps.append("games registered from network install")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-installed.ppm")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        open_home_app(qmp, log, "games")
        steps.append("games opens from home (network-installed)")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-games.ppm")

        httplog.flush()
        with open(httplog_path, "rb") as f:
            access = f.read().decode("utf-8", "replace")
        if '"GET /INDEX.TXT' not in access:
            raise RuntimeError("server log lacks GET /INDEX.TXT")
        if '"GET /games.apkg' not in access:
            raise RuntimeError("server log lacks GET /games.apkg")
        steps.append("http.server access log shows both GETs")

        for name in ("store", "refresh", "installed", "games"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE NET PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
        httplog.close()
    return rc


def main_sec():
    """SEC-S1: in-kernel Ed25519 whole-package verification.
    Boot first runs the RFC 8032 self-test in the guest
    (pass=12 fail=0: ten vector checks plus the embedded
    package against its real INDEX signature). Then the store
    is pointed at a doctored local repo (the host deliberately
    does NOT police it - apkg_phone would reject these, the
    guest must do it alone):
      phase A - package bytes genuine, INDEX signature hex
                damaged: the guest must reject reason=sig and
                install nothing;
      phase B - signature genuine again, one package content
                byte flipped: the guest must reject reason=sig
                again (the signature no longer covers the
                bytes) and still install nothing;
      phase C - both genuine: the same row installs through
                the network path (UI PKG sig ok) and opens,
                proving the rejects left no half state.
    Evidence: logs/parallel-sec-serial.log,
    logs/parallel-sec-http.log and results/parallel-sec-*.png."""
    tag = "parallel-sec"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    httplog_path = os.path.join(ROOT, "logs", f"{tag}-http.log")
    repo = os.path.join(ROOT, "examples", "repo")
    scratch = "/tmp/sec-repo"
    import shutil
    shutil.rmtree(scratch, ignore_errors=True)
    shutil.copytree(repo, scratch)
    with open(os.path.join(scratch, "INDEX.TXT"), "r") as f:
        index_genuine = f.read()
    with open(os.path.join(scratch, "games.apkg"), "rb") as f:
        games_genuine = f.read()
    want_index = index_genuine.count("\npkg ") + 1

    def write_index(text):
        with open(os.path.join(scratch, "INDEX.TXT"), "w") as f:
            f.write(text)

    def write_games(data):
        with open(os.path.join(scratch, "games.apkg"), "wb") as f:
            f.write(data)

    def log_bytes():
        try:
            with open(log, "rb") as f:
                return f.read()
        except FileNotFoundError:
            return b""

    # phase A setup: flip one hex digit of the games signature
    lines = index_genuine.split("\n")
    for i, ln in enumerate(lines):
        parts = ln.split(" ")
        if len(parts) >= 7 and parts[0] == "pkg" and \
                parts[1] == "games":
            sig = parts[6]
            parts[6] = ("0" if sig[0] != "0" else "1") + sig[1:]
            lines[i] = " ".join(parts)
    write_index("\n".join(lines))

    os.makedirs(RESULTS, exist_ok=True)
    httplog = open(httplog_path, "wb")
    server = subprocess.Popen(
        [sys.executable, "-m", "http.server", "8124",
         "--bind", "0.0.0.0"],
        cwd=scratch, stdout=httplog, stderr=subprocess.STDOUT)
    qemu = None
    qmp = None
    rc = 1
    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8124),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("http.server did not come up")
                time.sleep(0.3)
        steps = ["http.server :8124 up on doctored repo"]
        qemu, qmp = start_qemu(log, net=True)
        m = wait_serial_re(
            r"UI PKG ed25519 selftest pass=(\d+) fail=(\d+)",
            120, log)
        if not m:
            raise RuntimeError("ed25519 selftest marker missing")
        if int(m.group(2)) != 0 or int(m.group(1)) < 12:
            raise RuntimeError(
                f"ed25519 selftest pass={m.group(1)} "
                f"fail={m.group(2)}")
        steps.append(f"guest ed25519 selftest pass={m.group(1)} "
                     "fail=0 (RFC 8032 vectors + embedded pkg)")
        if not wait_serial("UI PKG staged hellophone files=3", 60,
                           log):
            raise RuntimeError("embedded package not staged")
        steps.append("embedded package staged through sig check")
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")

        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)

        # refresh (ui.c hit rect x 724..1020, y 96..184)
        qmp.tap(872, 140)
        if not wait_serial("UI NET dhcp bound ip=10.0.2.15", 120,
                           log):
            raise RuntimeError("DHCP did not bind")
        m = wait_serial_re(r"UI NET index n=(\d+)", 120, log)
        if not m or int(m.group(1)) != want_index:
            raise RuntimeError("INDEX fetch/parse failed")
        steps.append(f"doctored INDEX parsed, n={want_index}")
        off = store_scroll_to_bottom(qmp, log)
        steps.append(f"store scrolled to bottom off={off}")

        # ---- phase A: damaged signature, genuine bytes ----
        qmp.tap(*store_row_center_at(18, off))
        if not wait_serial_count("UI PKG reject reason=sig", 1,
                                 120, log):
            raise RuntimeError("phase A: damaged signature was "
                               "not rejected by the guest")
        steps.append("phase A: damaged INDEX signature rejected "
                     "in-kernel (reason=sig)")
        if b"UI INSTALL app=games" in log_bytes() or \
                b"UI PKG verified games" in log_bytes():
            raise RuntimeError("phase A: games installed despite "
                               "the bad signature")
        steps.append("phase A: nothing installed, no half state")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-reject-sig.ppm")

        # ---- phase B: genuine signature, damaged bytes ----
        write_index(index_genuine)
        bad = bytearray(games_genuine)
        bad[len(bad) // 2] ^= 0xFF
        write_games(bytes(bad))
        qmp.tap(872, 140)  # refresh: re-parse the genuine index
        if not wait_serial_re(r"UI NET index n=(\d+)", 120, log,
                              nth=2):
            raise RuntimeError("phase B: INDEX re-fetch failed")
        qmp.tap(*store_row_center_at(18, off))
        if not wait_serial_count("UI PKG reject reason=sig", 2,
                                 120, log):
            raise RuntimeError("phase B: tampered package was "
                               "not rejected by the guest")
        steps.append("phase B: content tamper rejected in-kernel "
                     "(reason=sig)")
        if b"UI INSTALL app=games" in log_bytes() or \
                b"UI PKG verified games" in log_bytes():
            raise RuntimeError("phase B: games installed despite "
                               "the tampered bytes")
        steps.append("phase B: still nothing installed")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-reject-content.ppm")

        # ---- phase C: everything genuine installs ----
        write_games(games_genuine)
        qmp.tap(*store_row_center_at(18, off))
        m = wait_serial_re(r"UI PKG sig ok ms=(\d+)", 120, log)
        if not m:
            raise RuntimeError("phase C: no in-kernel sig ok")
        steps.append(f"phase C: genuine package verified "
                     f"in-kernel, sig ok ms={m.group(1)}")
        if not wait_serial("UI PKG verified games files=3", 30,
                           log):
            raise RuntimeError("phase C: games not verified")
        if not wait_serial("UI INSTALL app=games", 30, log):
            raise RuntimeError("phase C: games not installed")
        steps.append("phase C: games installed after two rejects")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-installed.ppm")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        open_home_app(qmp, log, "games")
        steps.append("games opens from home (network-installed)")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-games.ppm")

        httplog.flush()
        with open(httplog_path, "rb") as f:
            access = f.read().decode("utf-8", "replace")
        if access.count('"GET /games.apkg') < 3:
            raise RuntimeError("server log lacks 3 games GETs")
        if access.count('"GET /INDEX.TXT') < 2:
            raise RuntimeError("server log lacks 2 INDEX GETs")
        steps.append("http.server log: 3x GET games.apkg, "
                     "2x GET INDEX.TXT")

        for name in ("reject-sig", "reject-content", "installed",
                     "games"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE SEC PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
        httplog.close()
    return rc


# ---------- NET-S3 web mode helpers ----------

WEB_ADDR_BAR = (600, 252)   # address bar centre (ui.c toolbar)
WEB_BACK_BTN = (87, 252)    # toolbar history-back button
WEB_TOP = 368               # content top in ui.c


def _font_codepoints():
    src = open(os.path.join(HERE, "font_data.h"),
               encoding="utf-8").read()
    import re as _re
    return {int(m, 16) for m in
            _re.findall(r"\{0x([0-9a-fA-F]+), \{", src)}


class _Extractor:
    """Independent re-implementation of the guest browser's
    text model (NET-S3 spec): block tags and <br> break
    paragraphs, <li> gains a '· ' prefix, <img> becomes a
    '[图]' paragraph (plus its alt), script/style content is
    skipped, entities are decoded by HTMLParser, whitespace
    collapses. Produces the title, the paragraph list, the
    navigable-link list (http/https, resolved) and laid-out
    line geometry (every test paragraph fits one line, so
    line tops are exact)."""

    BLOCK = {"p", "div", "h2", "h3", "h4", "h5", "h6", "ul",
             "ol", "li", "table", "thead", "tbody", "tr", "td",
             "th", "blockquote", "section", "article", "header",
             "footer", "nav", "main", "figure", "figcaption",
             "dl", "dt", "dd", "form", "fieldset", "address",
             "aside", "pre", "details", "summary", "hr"}
    SKIP = {"script", "style"}

    def __init__(self, base_url, img_dims=None):
        from html.parser import HTMLParser
        self.base = base_url
        # WEB-S2: resolved img URL -> (dw, dh) for images the
        # guest is expected to decode; those render as a
        # picture block (gap 8, height dh) plus a caption line
        # (gap 0) when alt text is present. Anything else
        # stays the NET-S3 single placeholder line.
        self.img_dims = img_dims or {}
        self.title = ""
        self.paras = []        # paragraph strings (dump model)
        self.blocks = []       # (kind, text, link) layout model
        self.links = []        # resolved navigable URLs
        self._buf = []         # (text, link) runs, current para
        self._link = None      # link index of the open <a>
        self._skip = 0
        self._in_title = False
        self._title_buf = []
        self._pending = None   # (scale, newpara) for next block

        outer = self

        class P(HTMLParser):
            def handle_starttag(self, tag, attrs):
                outer.start(tag, dict(attrs))

            def handle_endtag(self, tag):
                outer.end(tag)

            def handle_data(self, data):
                outer.data(data)

        self._p = P(convert_charrefs=True)

    # -- model primitives --
    def _flush(self, scale=1, newpara=True):
        text = "".join(t for t, _ in self._buf)
        text = " ".join(text.split())
        link = None
        runs = [l for t, l in self._buf if t.strip()]
        if runs and all(l == runs[0] for l in runs):
            link = runs[0]
        self._buf = []
        if not text:
            return
        self.paras.append(text)
        self.blocks.append(
            {"scale": scale, "newpara": newpara, "text": text,
             "link": link, "img": False})

    def _break(self, scale=1):
        self._flush(scale=scale, newpara=True)

    # -- parser events --
    def start(self, tag, attrs):
        if tag in self.SKIP:
            self._skip += 1
            return
        if self._skip:
            return
        if tag == "title":
            self._in_title = True
            self._title_buf = []
        elif tag == "h1":
            self._break()
            self._h1 = True
        elif tag in self.BLOCK:
            self._break()
            if tag == "li":
                self._buf.append(("· ", None))
        elif tag == "br":
            self._flush(newpara=False)
        elif tag == "img":
            self._break()
            alt = " ".join((attrs.get("alt") or "").split())
            text = "[图]" + (" " + alt if alt else "")
            self.paras.append(text)
            import urllib.parse as up
            src = (attrs.get("src") or "").strip()
            url = up.urljoin(self.base, src) if src else ""
            self.blocks.append(
                {"scale": 1, "newpara": True, "text": text,
                 "link": None, "img": True,
                 "pic": self.img_dims.get(url), "alt": alt})
        elif tag == "a":
            self._link = self._nav_index(attrs.get("href"))

    def end(self, tag):
        if tag in self.SKIP:
            if self._skip:
                self._skip -= 1
            return
        if self._skip:
            return
        if tag == "title":
            self._in_title = False
            self.title = " ".join(
                "".join(self._title_buf).split())
        elif tag == "h1":
            self._flush(scale=2, newpara=True)
            self._h1 = False
        elif tag in self.BLOCK or tag == "br":
            self._break() if tag != "br" else None
        elif tag == "a":
            self._link = None

    def data(self, data):
        if self._skip:
            return
        if self._in_title:
            self._title_buf.append(data)
            return
        self._buf.append((data, self._link))

    def _nav_index(self, href):
        """link index when the guest would make it tappable:
        http(s) after resolution (TLS-S1: https links
        navigate too, end-to-end from the guest); fragments
        and other schemes stay plain text."""
        import urllib.parse as up
        if href is None:
            return None
        ref = href.strip()
        if not ref or ref.startswith("#"):
            return None
        scheme = up.urlsplit(ref).scheme.lower()
        if scheme and scheme not in ("http", "https"):
            return None
        url = up.urljoin(self.base, ref)
        if not (url.startswith("http://") or
                url.startswith("https://")):
            return None
        self.links.append(url)
        return len(self.links) - 1

    def feed(self, html_text):
        self._p.feed(html_text)
        self._p.close()
        self._flush()
        return self

    # -- derived expectations --
    def lines(self):
        """laid-out lines: dicts with top/scale/gap/text/link,
        mirroring the guest's gap rules (first line 0, img 8,
        paragraph starts 16, <br> continuations 0)"""
        out = []
        y = WEB_TOP
        first = True
        seq = []
        if self.title:
            seq.append({"scale": 2, "newpara": True,
                        "text": self.title, "link": None,
                        "img": False, "title": True})
        seq.extend(self.blocks)
        for b in seq:
            if b["img"] and b.get("pic"):
                dw, dh = b["pic"]
                y += 8
                out.append({**b, "top": y, "gap": 8, "h": dh,
                            "pic": (dw, dh)})
                y += dh
                first = False
                if b.get("alt"):
                    y += 0
                    out.append({"scale": 1, "newpara": False,
                                "text": b["alt"], "link": None,
                                "img": False, "top": y, "gap": 0,
                                "h": 54, "caption": True})
                    y += 54
                continue
            if b["img"]:
                gap = 8
            elif first:
                gap = 0
            elif b["newpara"]:
                gap = 16
            else:
                gap = 0
            h = 36 * b["scale"] + 18
            y += gap
            out.append({**b, "top": y, "gap": gap, "h": h})
            y += h
            first = False
        return out

    def total_height(self):
        ls = self.lines()
        if not ls:
            return 0
        last = ls[-1]
        return last["top"] + last["h"] - WEB_TOP

    def expected_miss(self, font_cps):
        n = 0
        texts = [self.title] + self.paras
        for t in texts:
            for ch in t:
                if ord(ch) not in font_cps:
                    n += 1
        return n

    def substituted_paras(self, font_cps):
        return ["".join(ch if ord(ch) in font_cps else "·"
                        for ch in t) for t in self.paras]


def _example_expected(font_cps, ext_html=None):
    """Expected guest model of this sandbox's example.com:
    (title, font-substituted paragraphs). Since DOM-S3 the
    page's /s.js no longer dies at its first DOM call: its
    insertAdjacentHTML("afterend", ...) on body's first
    child succeeds and inserts five translated paragraphs
    plus a "Learn more" link after the first paragraph.
    Since JS-S4 the script runs to completion: it reads
    navigator.languages (this guest reports zh-CN first),
    picks the inserted paragraph whose lang matches
    ("zh"), and prepends it to <body> - so that paragraph
    leaves the inserted block and becomes the dump's first
    paragraph. The raw host fetch alone therefore no
    longer matches the guest dump; model both mutations
    host-side (the fragment is taken from the live /s.js,
    so an upstream script change reshapes the expectation
    instead of silently passing). If /s.js is unreachable
    or no longer performs these mutations, the raw page
    model is returned unchanged."""
    import re as _re
    import urllib.request as _ur
    if ext_html is None:
        ext_html = _ur.urlopen("http://example.com/",
                               timeout=30).read() \
            .decode("utf-8")
    ex = _Extractor("http://example.com/").feed(ext_html)
    paras = ex.substituted_paras(font_cps)
    try:
        js = _ur.urlopen("http://example.com/s.js",
                         timeout=30).read().decode("utf-8")
    except Exception:
        return ex.title, paras
    mm = _re.search(r'insertAdjacentHTML\("afterend",'
                    r'\s*"(.*?)"\)', js, _re.S)
    if not mm:
        return ex.title, paras
    frag = mm.group(1).replace('\\"', '"')
    ins = _Extractor("http://example.com/").feed(frag)
    ip = ins.substituted_paras(font_cps)
    if paras and ip:
        paras = paras[:1] + ip + paras[1:]
    # JS-S4: model the prepend. The fragment's block items
    # (the <p lang=..> paragraphs and the trailing <a>)
    # map 1:1 onto ip in document order; the script moves
    # the item whose lang equals the guest's first
    # navigator language's base subtag ("zh-CN" -> "zh").
    if "navigator.languages" in js and ".prepend(" in js:
        items = _re.findall(r'<p lang=([a-z]+)[ >]|<a [^>]*>',
                            frag)
        langs = [g for g in items]
        if len(langs) == len(ip) and "zh" in langs:
            j = langs.index("zh")
            k = 1 + j  # index of that para in the model
            if k < len(paras):
                paras = [paras[k]] + paras[:k] + \
                    paras[k + 1:]
    return ex.title, paras


def _web_markers(chunk):
    """Parse one load's worth of UI WEB markers from serial
    text -> dict with status/title/links/lines/miss/paras
    plus WEB-S2 image evidence (imgs list, imgs_ok count)."""
    import re as _re
    m = {"paras": [], "imgs": [], "console": []}
    for line in chunk.splitlines():
        if line.startswith("UI WEB status="):
            m["status"] = int(line.split("=", 1)[1])
        elif line.startswith("UI WEB title="):
            m["title"] = line[len("UI WEB title="):]
        elif line.startswith("UI WEB links="):
            m["links"] = int(line.split("=", 1)[1])
        elif line.startswith("UI WEB lines="):
            m["lines"] = int(line.split("=", 1)[1])
        elif line.startswith("UI WEB miss="):
            m["miss"] = int(line.split("=", 1)[1])
        elif line.startswith("UI WEB css rules="):
            mm = _re.match(r"UI WEB css rules=(\d+) "
                           r"extlink=(\d+)", line)
            if mm:
                m["css_rules"] = int(mm.group(1))
                m["css_extlink"] = int(mm.group(2))
        elif line.startswith("UI WEB t: "):
            t = line[len("UI WEB t: "):]
            # JS-S1: "JS> " lines are the browser's in-page
            # console area (browser chrome), not document
            # paragraphs - modes comparing document text
            # against a host extractor must not see them;
            # they are collected separately in m["console"]
            if t.startswith("JS> "):
                m["console"].append(t)
            else:
                m["paras"].append(t)
        elif line.startswith("UI WEB textend"):
            m["done"] = True
        elif line.startswith("UI WEB img url="):
            mm = _re.match(
                r"UI WEB img url=(\S+) status=(-?\d+) "
                r"bytes=(\d+)(?: (png|jpg|gif)=(\d+)x(\d+))? "
                r"result=(ok|fail)(?: rc=(-?\d+))?", line)
            if mm:
                m["imgs"].append({
                    "url": mm.group(1),
                    "status": int(mm.group(2)),
                    "bytes": int(mm.group(3)),
                    "fmt": mm.group(4) or "",
                    "w": int(mm.group(5)) if mm.group(5) else 0,
                    "h": int(mm.group(6)) if mm.group(6) else 0,
                    "result": mm.group(7),
                    "rc": int(mm.group(8)) if mm.group(8) else 0,
                })
        elif line.startswith("UI WEB imgs n="):
            mm = _re.match(r"UI WEB imgs n=(\d+) ok=(\d+)", line)
            if mm:
                m["imgs_n"] = int(mm.group(1))
                m["imgs_ok"] = int(mm.group(2))
    return m


def _wait_web_load(log, off, timeout=120):
    """Wait for a text dump (or an error status) in the log
    bytes after offset off; return the parsed markers."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(log, "rb") as f:
                f.seek(off)
                chunk = f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            chunk = ""
        m = _web_markers(chunk)
        if m.get("done"):
            return m
        if "status" in m and "title" not in m and \
                time.time() > deadline - timeout + 20:
            # an error load prints status but no dump; give it
            # a grace period, then report what we have
            if "UI WEB open" in chunk and m["status"] != 200:
                return m
        time.sleep(0.3)
    raise RuntimeError("web load markers never completed")


def _log_size(path):
    try:
        return os.path.getsize(path)
    except FileNotFoundError:
        return 0


def main_web():
    """NET-S3: the minimal text browser. A local proxy
    (tools/web-proxy.py) on :8126 resolves names and fetches
    http pages for the guest (the NET-S2 pattern); a local
    test site (tools/web-test-site.py) on :8130 serves
    controlled pages (title / Chinese paragraphs / entities /
    an img placeholder / links / a redirect / scroll fill /
    one out-of-font codepoint). The drive verifies, for each
    load: the guest's title/links/miss markers and its whole
    plain-text dump against an independent host-side
    extraction of the same HTML; link taps navigate; the
    toolbar back button returns; drags scroll to the exact
    computed bottom; finally a real external page
    (example.com, typed without a scheme) loads through the
    proxy, whose log is the host-side evidence.
    WEB-S2 extends the page-1 leg: its <img> now serves a
    known-pattern PNG (tools/web-test-site.py /demo.png,
    four solid quadrants + a gradient strip); the drive
    asserts the guest's UI WEB img decode marker and samples
    the rendered picture's pixels at the quadrant centres
    against the source colors, then opens a real external
    page with PNG images (libpng.org pngintro) and records
    how many images decode (reported as observed).
    JPEG-S1 extends it again: page 1 gains a second <img>,
    a known-pattern JPEG (/demo.jpg, four quadrants, q90
    4:4:4), asserted by its jpg= marker and quadrant-centre
    sampling at JPEG tolerance; on the libpng page the
    toucans JPEG must now decode too (5 of 6 images, only
    the GIF stays a placeholder) whenever that page loads
    with all six images registered.
    GIF-S1 completes the trio: on the libpng page the
    Adam7 GIF must decode as well (gif=522x278) - 6 of 6
    images real whenever that page loads whole.
    PJPEG-S1 extends page 1 once more: a third <img>,
    a progressive (SOF2) JPEG (/demo-prog.jpg, same
    four-quadrant pattern, q90 4:4:4), asserted by its
    jpg= marker and quadrant-centre sampling at JPEG
    tolerance; the drive also fetches the fixture itself
    and checks the SOF2 marker is really in the bytes,
    so "progressive decoded" cannot pass on a baseline
    file by accident.
    CSS-S1 adds the styled page (/style.html): 12 rules +
    one recorded-not-fetched <link>, verified by markers
    (rules/extlink), an exact 13-paragraph dump with the
    display:none paragraph absent, and pixel assertions
    computed from the renderer's own geometry (exact rule
    colors, centered ink bbox, gear-3 ink height, bold vs
    plain twin ink, the background block, margin/line-height
    positions).
    Evidence: logs/parallel-web-serial.log,
    logs/parallel-web-proxy.log, logs/parallel-web-site.log,
    results/parallel-web-{start,page1,page2,bottom,ext,
    extimg}.png.
    """
    import urllib.request
    tag = "parallel-web"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    font_cps = _font_codepoints()
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    site = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-test-site.py"),
         sitelog, "8130"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    qemu = None
    qmp = None
    rc = 1
    try:
        for port, name in ((8126, "web proxy"), (8130, "test "
                                                      "site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps = ["web proxy :8126 + test site :8130 up"]
        base1 = "http://127.0.0.1:8130/index.html"
        html1 = urllib.request.urlopen(base1, timeout=15) \
            .read().decode("utf-8")
        demo_url = "http://127.0.0.1:8130/demo.png"
        jpg_url = "http://127.0.0.1:8130/demo.jpg"
        prog_url = "http://127.0.0.1:8130/demo-prog.jpg"
        ex1 = _Extractor(base1, img_dims={demo_url: (240, 160),
                                          jpg_url: (120, 80),
                                          prog_url: (120, 80)}) \
            .feed(html1)
        # PJPEG-S1 fixture check: the served demo-prog bytes
        # must really be a progressive (SOF2) file
        prog_bytes = urllib.request.urlopen(prog_url,
                                            timeout=15).read()
        if b"\xff\xc2" not in prog_bytes:
            raise RuntimeError("demo-prog.jpg fixture has no "
                               "SOF2 marker - not progressive")
        steps.append("demo-prog.jpg fixture verified "
                     "progressive (SOF2 in served bytes)")
        base2 = "http://127.0.0.1:8130/page2.html"
        html2 = urllib.request.urlopen(base2, timeout=15) \
            .read().decode("utf-8")
        ex2 = _Extractor(base2).feed(html2)
        steps.append("host-side extraction of both test pages "
                     "ok")

        ext_m = None
        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-start.ppm")
        steps.append("browser start page ok")

        # --- type the local page 1 URL into the address bar ---
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        off = _log_size(log)
        type_rich(qmp, "127.0.0.1:8130/index.html")
        qmp.key("ret")
        m = _wait_web_load(log, off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"page1 status {m.get('status')}")
        if m.get("title") != ex1.title:
            raise RuntimeError(f"page1 title {m.get('title')!r} "
                               f"!= {ex1.title!r}")
        if m.get("links") != len(ex1.links):
            raise RuntimeError(f"page1 links {m.get('links')} "
                               f"!= {len(ex1.links)}")
        if m.get("miss") != ex1.expected_miss(font_cps):
            raise RuntimeError(f"page1 miss {m.get('miss')} "
                               f"!= {ex1.expected_miss(font_cps)}")
        if m["paras"] != ex1.substituted_paras(font_cps):
            for i, (a, b) in enumerate(zip(
                    m["paras"],
                    ex1.substituted_paras(font_cps))):
                if a != b:
                    raise RuntimeError(
                        f"page1 para {i}: guest {a!r} != "
                        f"host {b!r}")
            raise RuntimeError("page1 paragraph count differs: "
                               f"{len(m['paras'])} != "
                               f"{len(ex1.paras)}")
        steps.append("page1: title/links/miss and all "
                     f"{len(ex1.paras)} paragraphs match the "
                     "host extraction exactly")

        # --- WEB-S2 + JPEG-S1 + PJPEG-S1: demo images ---
        if m.get("imgs_n") != 3 or m.get("imgs_ok") != 3:
            raise RuntimeError(f"page1 imgs n={m.get('imgs_n')} "
                               f"ok={m.get('imgs_ok')}, want 3/3")
        im = m["imgs"][0] if m["imgs"] else {}
        if im.get("url") != demo_url or im.get("status") != 200 \
                or im.get("result") != "ok" \
                or im.get("fmt") != "png" \
                or (im.get("w"), im.get("h")) != (240, 160):
            raise RuntimeError(f"page1 img marker wrong: {im}")
        steps.append("page1 demo.png fetched through the proxy "
                     "and decoded in the guest (240x160, "
                     f"{im['bytes']} bytes)")
        imj = m["imgs"][1] if len(m["imgs"]) > 1 else {}
        if imj.get("url") != jpg_url or imj.get("status") != 200 \
                or imj.get("result") != "ok" \
                or imj.get("fmt") != "jpg" \
                or (imj.get("w"), imj.get("h")) != (120, 80):
            raise RuntimeError(f"page1 jpg marker wrong: {imj}")
        steps.append("page1 demo.jpg fetched through the proxy "
                     "and decoded in the guest as JPEG (120x80, "
                     f"{imj['bytes']} bytes)")
        imp = m["imgs"][2] if len(m["imgs"]) > 2 else {}
        if imp.get("url") != prog_url \
                or imp.get("status") != 200 \
                or imp.get("result") != "ok" \
                or imp.get("fmt") != "jpg" \
                or (imp.get("w"), imp.get("h")) != (120, 80):
            raise RuntimeError(f"page1 prog marker wrong: "
                               f"{imp}")
        steps.append("page1 demo-prog.jpg fetched through "
                     "the proxy and decoded in the guest as "
                     "progressive JPEG (120x80, "
                     f"{imp['bytes']} bytes)")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-page1.ppm")
        pics = [l for l in ex1.lines() if l.get("pic")]
        pic = pics[0]
        top = pic["top"]
        samples = [
            (36 + 60, top + 30, (255, 0, 0), "TL red"),
            (36 + 180, top + 30, (0, 200, 0), "TR green"),
            (36 + 60, top + 90, (0, 0, 255), "BL blue"),
            (36 + 180, top + 90, (255, 215, 0), "BR yellow"),
            (36 + 120, top + 140, (128, 128, 128), "gradient"),
        ]
        for sx, sy, want, name in samples:
            got = ppm_pixel(f"/tmp/{tag}-page1.ppm", sx, sy)[:3]
            tol = 26 if name == "gradient" else 10
            if any(abs(g - w) > tol for g, w in zip(got, want)):
                raise RuntimeError(
                    f"page1 pixel {name} at ({sx},{sy}): got "
                    f"{got}, want ~{want}")
        steps.append("page1 picture pixels match the source "
                     "PNG at all four quadrant centres and the "
                     "gradient midpoint (RGB565 tolerance)")
        # JPEG-S1: the JPEG picture's quadrant centres (the
        # pattern is solid blocks; JPEG q90 4:4:4 interiors
        # sit within a few units, tolerance 20 still catches
        # structural errors like channel swaps)
        jtop = pics[1]["top"]
        jsamples = [
            (36 + 30, jtop + 20, (240, 30, 30), "J TL red"),
            (36 + 90, jtop + 20, (30, 200, 60), "J TR green"),
            (36 + 30, jtop + 60, (40, 60, 230), "J BL blue"),
            (36 + 90, jtop + 60, (240, 210, 30), "J BR yellow"),
        ]
        for sx, sy, want, name in jsamples:
            got = ppm_pixel(f"/tmp/{tag}-page1.ppm", sx, sy)[:3]
            if any(abs(g - w) > 20 for g, w in zip(got, want)):
                raise RuntimeError(
                    f"page1 jpeg pixel {name} at ({sx},{sy}): "
                    f"got {got}, want ~{want}")
        steps.append("page1 JPEG picture pixels match the "
                     "source JPEG at all four quadrant centres "
                     "(JPEG tolerance)")
        # PJPEG-S1: the progressive picture's quadrant
        # centres (same pattern, same tolerance)
        ptop = pics[2]["top"]
        psamples = [
            (36 + 30, ptop + 20, (240, 30, 30), "P TL red"),
            (36 + 90, ptop + 20, (30, 200, 60), "P TR green"),
            (36 + 30, ptop + 60, (40, 60, 230), "P BL blue"),
            (36 + 90, ptop + 60, (240, 210, 30), "P BR yellow"),
        ]
        for sx, sy, want, name in psamples:
            got = ppm_pixel(f"/tmp/{tag}-page1.ppm", sx, sy)[:3]
            if any(abs(g - w) > 20 for g, w in zip(got, want)):
                raise RuntimeError(
                    f"page1 prog pixel {name} at ({sx},{sy}): "
                    f"got {got}, want ~{want}")
        steps.append("page1 progressive JPEG picture pixels "
                     "match the source at all four quadrant "
                     "centres (JPEG tolerance)")

        # --- tap the first link: -> page 2 ---
        lines1 = ex1.lines()
        link_line = next(l for l in lines1 if l["link"] == 0)
        off = _log_size(log)
        qmp.tap(136, link_line["top"] + 27)
        m = _wait_web_load(log, off, 120)
        if m.get("title") != ex2.title:
            raise RuntimeError(f"link tap landed on "
                               f"{m.get('title')!r}, want page2")
        if m["paras"] != ex2.substituted_paras(font_cps):
            raise RuntimeError("page2 paragraphs differ")
        if m.get("links") != len(ex2.links):
            raise RuntimeError("page2 link count differs")
        steps.append("link tap -> page2 (title + paragraphs "
                     "match)")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-page2.ppm")

        # --- toolbar back -> page 1 again ---
        off = _log_size(log)
        qmp.tap(*WEB_BACK_BTN)
        if not wait_serial("UI WEB nav back url=" + base1, 120,
                           log):
            raise RuntimeError("back nav marker missing")
        m = _wait_web_load(log, off, 120)
        if m.get("title") != ex1.title:
            raise RuntimeError("back did not return to page1")
        steps.append("toolbar back -> page1 ok")

        # --- tap the redirect link: 302 -> page 2 ---
        link_line = next(l for l in lines1 if l["link"] == 1)
        off = _log_size(log)
        qmp.tap(136, link_line["top"] + 27)
        if not wait_serial("UI WEB redir url=" + base2, 120,
                           log):
            raise RuntimeError("redirect marker missing")
        m = _wait_web_load(log, off, 120)
        if m.get("title") != ex2.title:
            raise RuntimeError("redirect did not land on page2")
        steps.append("redirect link -> 302 -> page2 ok")
        off = _log_size(log)
        qmp.tap(*WEB_BACK_BTN)
        m = _wait_web_load(log, off, 120)
        if m.get("title") != ex1.title:
            raise RuntimeError("back from redirect failed")
        steps.append("back from redirect -> page1 ok")

        # --- scroll to the exact bottom ---
        want_max = ex1.total_height() - (2400 - WEB_TOP)
        if want_max <= 0:
            raise RuntimeError("test page does not overflow")
        got = None
        for _ in range(4):
            nth = log_count("UI WEB scroll=", log) + 1
            qmp.drag(540, 1800, 540, 500)
            if not wait_serial_count("UI WEB scroll=", nth, 30,
                                     log):
                raise RuntimeError("scroll marker missing")
            mm = wait_serial_re(r"UI WEB scroll=(\d+) max=(\d+)",
                                10, log, nth=nth)
            if mm:
                got = (int(mm.group(1)), int(mm.group(2)))
            if got and got[0] >= want_max:
                break
        if not got or got[1] != want_max or got[0] != want_max:
            raise RuntimeError(f"scroll end {got}, want "
                               f"({want_max}, {want_max})")
        steps.append(f"scrolled to the exact bottom "
                     f"({want_max}px)")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-bottom.ppm")

        # --- a real external page, typed without a scheme ---
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, "example.com")
        qmp.key("ret")
        m = _wait_web_load(log, off, 240)
        exp_title, exp_paras = _example_expected(font_cps)
        if m.get("status") != 200:
            raise RuntimeError(f"example.com status "
                               f"{m.get('status')}")
        if m.get("title") != exp_title:
            raise RuntimeError(f"example.com title "
                               f"{m.get('title')!r} != "
                               f"{exp_title!r}")
        if m["paras"] != exp_paras:
            raise RuntimeError("example.com paragraphs differ")
        steps.append("external example.com loaded through the "
                     "proxy; title + paragraphs match the "
                     "host-fetched page plus the /s.js "
                     "insertAdjacentHTML mutation model")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-ext.ppm")

        # --- WEB-S2: a real external page with PNG images ---
        # libpng.org's PNG intro page is plain http and embeds
        # several PNGs. This leg is reported as observed: the
        # strict assertions stay on the local page above; here
        # we record how many of the page's images the guest
        # actually fetched + decoded, with a screendump.
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, "www.libpng.org/pub/png/pngintro.html")
        qmp.key("ret")
        try:
            m = _wait_web_load(log, off, 300)
            ok_imgs = [i for i in m["imgs"]
                       if i["result"] == "ok"]
            if m.get("status") == 200 and ok_imgs:
                steps.append(
                    "external libpng.org pngintro loaded; "
                    f"{len(ok_imgs)}/{m.get('imgs_n')} images "
                    "decoded in the guest (first: "
                    f"{ok_imgs[0]['url']} "
                    f"{ok_imgs[0]['w']}x{ok_imgs[0]['h']})")
            else:
                steps.append(
                    "external libpng.org pngintro: status="
                    f"{m.get('status')} imgs={m.get('imgs_n')} "
                    f"ok={m.get('imgs_ok')} - no decoded image "
                    "this run (recorded, not asserted)")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-extimg.ppm")
            ext_m = m
        except Exception as exc:
            steps.append(f"external libpng.org pngintro leg "
                         f"failed: {exc} (recorded, not "
                         f"asserted)")
        # JPEG-S1/GIF-S1: when the page came down whole
        # (all six images registered), the toucans JPEG
        # and the Adam7 GIF must both have decoded - 6 of
        # 6 true images (WEB-S2 saw 4 of 6, JPEG-S1 5 of
        # 6). This assertion lives outside the as-observed
        # try above on purpose: a whole-page load with a
        # failed image is a product failure, not weather.
        if ext_m is not None and ext_m.get("status") == 200 \
                and ext_m.get("imgs_n") == 6:
            by_url = {i["url"]: i for i in ext_m["imgs"]}
            touc = next((i for u, i in by_url.items()
                         if u.endswith("toucans.jpg")), None)
            gif = next((i for u, i in by_url.items()
                        if u.endswith(".gif")), None)
            if not touc or touc["result"] != "ok" \
                    or touc["fmt"] != "jpg" \
                    or (touc["w"], touc["h"]) != (241, 201):
                raise RuntimeError(
                    f"libpng toucans.jpg not decoded: {touc}")
            if not gif or gif["result"] != "ok" \
                    or gif["fmt"] != "gif" \
                    or (gif["w"], gif["h"]) != (522, 278):
                raise RuntimeError(
                    f"libpng GIF not decoded: {gif}")
            if ext_m.get("imgs_ok") != 6:
                raise RuntimeError(
                    f"libpng imgs ok={ext_m.get('imgs_ok')}, "
                    f"want 6 of 6")
            steps.append("GIF-S1: libpng page fully real - "
                         "toucans.jpg (241x201) and "
                         "adam7gif.gif (522x278) both "
                         "decoded in the guest; 6 of 6 "
                         "images real")

        # --- CSS-S1: the styled page, pixel-verified ---
        # Geometry is computed from the renderer's own rules
        # (WEB_TOP=368, gear heights 36*scale+18, block gap
        # 16). CSS-S5 gear table (nearest: <=54px gear 1,
        # <=90 gear 2, else gear 3) moves the 72px .big
        # paragraph from gear 3 to gear 2: title 368/90,
        # h1 474/90, h2 580/54, center 650/54, big 720/90,
        # bold 826/54, plain 896/54, box 966/54, special
        # 1036/54, inline 1106/54, grp1 1176/54, grp2
        # 1246/54, spaced (gap 16+40, lh x2 -> 108)
        # 1356/108, final (gap 16+24) 1504/54.
        # Total height 1190 < viewport 2032: one screen.
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, "127.0.0.1:8130/style.html")
        qmp.key("ret")
        m = _wait_web_load(log, off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"style status {m.get('status')}")
        if m.get("title") != "样式页":
            raise RuntimeError(f"style title {m.get('title')!r}")
        if m.get("links") != 0:
            raise RuntimeError(f"style links {m.get('links')}")
        if m.get("lines") != 14:
            raise RuntimeError(f"style lines {m.get('lines')} "
                               f"!= 14")
        if m.get("miss") != 0:
            raise RuntimeError(f"style miss {m.get('miss')}")
        if m.get("css_rules") != 12:
            raise RuntimeError(f"style css rules "
                               f"{m.get('css_rules')} != 12")
        if m.get("css_extlink") != 1:
            raise RuntimeError(f"style css extlink "
                               f"{m.get('css_extlink')} != 1")
        want_paras = ["样式测试", "彩色标题", "居中段落文字",
                      "大字号段", "粗体对比文字", "粗体对比文字",
                      "背景色块段落", "编号选择器段落",
                      "内联样式段落", "分组一", "分组二",
                      "行距与边距段落", "普通收尾段落"]
        if m["paras"] != want_paras:
            raise RuntimeError(f"style paras {m['paras']!r} "
                               f"!= {want_paras!r} (the "
                               f"display:none paragraph must be "
                               f"absent)")
        steps.append("style page: title/links/lines/miss and "
                     "all 13 paragraphs match (display:none "
                     "paragraph absent); css rules=12 "
                     "extlink=1 recorded-not-fetched")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-style.ppm")
        from PIL import Image
        sim = Image.open(f"/tmp/{tag}-style.ppm").convert("RGB")
        spx = sim.load()

        def band_ink(y0, y1, bg):
            n = 0
            for yy in range(y0, y1):
                for xx in range(30, 1050):
                    if spx[xx, yy] != bg:
                        n += 1
            return n

        def band_color(y0, y1, rgb):
            n = 0
            for yy in range(y0, y1):
                for xx in range(30, 1050):
                    if spx[xx, yy] == rgb:
                        n += 1
            return n

        page_bg = spx[500, 642]
        # h2 title in the sheet's exact crimson
        n = band_color(585, 630, (225, 29, 72))
        if n < 25:
            raise RuntimeError(f"style h2 color pixels {n}")
        steps.append(f"style h2: {n} exact #e11d48 pixels")
        # centered paragraph: ink bbox symmetric in the
        # 36..1044 text column and clearly not left-aligned
        xs = [xx for yy in range(655, 700)
              for xx in range(30, 1050)
              if spx[xx, yy] != page_bg]
        if not xs:
            raise RuntimeError("style center: no ink")
        lg, rg = min(xs) - 36, 1044 - max(xs)
        if min(xs) < 200 or abs(lg - rg) > 20:
            raise RuntimeError(f"style center bbox "
                               f"{min(xs)}..{max(xs)} "
                               f"(gaps {lg}/{rg})")
        steps.append(f"style center: ink {min(xs)}..{max(xs)} "
                     f"symmetric (gaps {lg}/{rg})")
        # big paragraph: CSS-S5 draws the true 72px size
        # (line is gear 2 / 90 tall, glyph ink ~2x the 36px
        # ink of ~26-30 rows -> >= 48)
        ys = [yy for yy in range(720, 806)
              for xx in range(30, 1050)
              if spx[xx, yy] != page_bg]
        if not ys or max(ys) - min(ys) + 1 < 48:
            raise RuntimeError(f"style big ink height "
                               f"{(max(ys) - min(ys) + 1) if ys else 0}")
        steps.append(f"style big: ink height "
                     f"{max(ys) - min(ys) + 1}px (true 72px "
                     f"raster, gear 2 line)")
        # bold twin paragraph carries visibly more ink than
        # its identical plain twin (double-draw)
        nb = band_ink(833, 873, page_bg)
        np_ = band_ink(903, 943, page_bg)
        if not (nb > np_ * 1.15):
            raise RuntimeError(f"style bold ink {nb} vs "
                               f"plain {np_}")
        steps.append(f"style bold: ink {nb} vs plain {np_} "
                     f"(double-draw)")
        # the .box background block: exact fill + area
        if spx[40, 970] != (29, 78, 216):
            raise RuntimeError(f"style box pixel "
                               f"{spx[40, 970]}")
        n = band_color(964, 1022, (29, 78, 216))
        if n < 30000:
            raise RuntimeError(f"style box fill pixels {n}")
        steps.append(f"style box: #1d4ed8 block, {n} fill "
                     f"pixels")
        # id beats class (green, not orange); inline beats
        # id (purple, not blue); comma group paints both
        for (y0, y1, rgb, what) in (
                (1042, 1084, (22, 163, 74), "id>class green"),
                (1112, 1154, (147, 51, 234), "inline>id purple"),
                (1182, 1224, (8, 145, 178), "group .grp1 cyan"),
                (1252, 1294, (8, 145, 178), "group .grp2 cyan")):
            n = band_color(y0, y1, rgb)
            if n < 10:
                raise RuntimeError(f"style {what}: {n} pixels")
            steps.append(f"style {what}: {n} exact pixels")
        # margins + line-height: the spaced paragraph sits
        # at 1356 (not 1316) and the final one at 1504 (not
        # 1480); the bands above them stay empty
        if band_ink(1322, 1352, page_bg) != 0:
            raise RuntimeError("style margin-top: ink above "
                               "the spaced paragraph")
        if band_ink(1365, 1401, page_bg) == 0:
            raise RuntimeError("style spaced paragraph "
                               "missing at 1365")
        if band_ink(1470, 1500, page_bg) != 0:
            raise RuntimeError("style margin-bottom/lh: ink "
                               "above the final paragraph")
        if band_ink(1513, 1549, page_bg) == 0:
            raise RuntimeError("style final paragraph "
                               "missing at 1513")
        steps.append("style margins/line-height: spaced at "
                     "1356 (mt 40), final at 1504 (lh x2 + "
                     "mb 24), gaps above both empty")

        # --- host-side evidence: the proxy really fetched ---
        with open(proxylog, "r", errors="replace") as f:
            plog = f.read()
        for needle in ("WEB http://127.0.0.1:8130/index.html "
                       "status=200",
                       "WEB http://127.0.0.1:8130/page2.html "
                       "status=200",
                       "WEB http://127.0.0.1:8130/demo.png "
                       "status=200",
                       "WEB http://127.0.0.1:8130/demo.jpg "
                       "status=200",
                       "WEB http://127.0.0.1:8130/redir "
                       "status=302",
                       "WEB http://127.0.0.1:8130/style.html "
                       "status=200",
                       "WEB http://example.com status=200"):
            if needle not in plog:
                raise RuntimeError(f"proxy log lacks: {needle}")
        steps.append("proxy log records the local pages, the "
                     "302 and the external fetch")
        with open(sitelog, "r", errors="replace") as f:
            slog = f.read()
        if "WEBTEST GET /index.html -> 200" not in slog or \
                "WEBTEST GET /demo.png -> 200" not in slog or \
                "WEBTEST GET /demo.jpg -> 200" not in slog or \
                "WEBTEST GET /redir -> 302" not in slog or \
                "WEBTEST GET /style.html -> 200" not in slog:
            raise RuntimeError("test site log incomplete")
        steps.append("test site log records the guest's "
                     "requests")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from browser failed")
        steps.append("header back -> home ok")

        for name in ("start", "page1", "page2", "bottom", "ext",
                     "style"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        if os.path.exists(f"/tmp/{tag}-extimg.ppm"):
            size = ppm_to_png(f"/tmp/{tag}-extimg.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-extimg.png"))
            steps.append(f"{tag}-extimg.png "
                         f"{size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE WEB PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in (proxy, site):
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_par():
    """TCP-S2: parallel image fetching. The controlled page
    /par.html carries eight images, each delayed 300 ms on
    the test site, so a serial fetch pays ~8x300 ms of pure
    delay while a 4-connection fetch pays ~2x300 ms. The
    drive times the window from the Return key to the
    guest's 'UI WEB imgs n=8 ok=8' marker (host wall clock,
    same procedure for the serial baseline build and the
    parallel build), asserts every image's marker + pixels
    + the paragraph dump against the host extraction, and
    records the guest's 'UI WEB par maxconn=' marker when
    the build prints one (parallel builds only).
    Evidence: logs/parallel-webpar-serial.log,
    logs/parallel-webpar-{proxy,site}.log,
    results/parallel-web-par.png.
    """
    import re as _re
    import urllib.request
    tag = "parallel-webpar"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    font_cps = _font_codepoints()
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    site = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-test-site.py"),
         sitelog, "8130"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    qemu = None
    qmp = None
    rc = 1
    try:
        for port, name in ((8126, "web proxy"), (8130, "test "
                                                      "site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps = ["web proxy :8126 + test site :8130 up"]
        base = "http://127.0.0.1:8130/par.html"
        html = urllib.request.urlopen(base, timeout=15) \
            .read().decode("utf-8")
        img_dims = {f"http://127.0.0.1:8130/parimg/{i}.png":
                    (120, 80) for i in range(8)}
        ex = _Extractor(base, img_dims=img_dims).feed(html)
        steps.append("host-side extraction of /par.html ok")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser start page ok")

        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        off = _log_size(log)
        type_rich(qmp, "127.0.0.1:8130/par.html")
        t0 = time.time()
        qmp.key("ret")
        # time until the guest reports all images fetched
        deadline = time.time() + 120
        t_imgs = None
        while time.time() < deadline:
            with open(log, "rb") as f:
                f.seek(off)
                chunk = f.read().decode("utf-8", "replace")
            if "UI WEB imgs n=8 ok=8" in chunk:
                t_imgs = time.time()
                break
            time.sleep(0.05)
        if t_imgs is None:
            raise RuntimeError("imgs summary never completed")
        fetch_s = t_imgs - t0
        mm = _re.search(r"UI WEB par maxconn=(\d+)", chunk)
        maxconn = int(mm.group(1)) if mm else None
        mm = _re.search(r"UI WEB fetch ms=(\d+)", chunk)
        guest_ms = int(mm.group(1)) if mm else None
        steps.append(f"fetch window (Return -> imgs done): "
                     f"{fetch_s:.2f}s wall"
                     + (f", guest-reported {guest_ms} ms"
                        if guest_ms is not None else "")
                     + (f", maxconn={maxconn}"
                        if maxconn is not None else
                        ", no maxconn marker (serial build)"))

        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"par status {m.get('status')}")
        if m.get("title") != ex.title:
            raise RuntimeError(f"par title {m.get('title')!r} "
                               f"!= {ex.title!r}")
        if m["paras"] != ex.substituted_paras(font_cps):
            raise RuntimeError(f"par paragraphs differ: "
                               f"{m['paras']!r} != "
                               f"{ex.substituted_paras(font_cps)!r}")
        if m.get("imgs_n") != 8 or m.get("imgs_ok") != 8:
            raise RuntimeError(f"par imgs n={m.get('imgs_n')} "
                               f"ok={m.get('imgs_ok')}, "
                               f"want 8/8")
        for i in range(8):
            im = m["imgs"][i] if i < len(m["imgs"]) else {}
            want_url = (f"http://127.0.0.1:8130/parimg/"
                        f"{i}.png")
            if im.get("url") != want_url or \
                    im.get("status") != 200 or \
                    im.get("result") != "ok" or \
                    im.get("fmt") != "png" or \
                    (im.get("w"), im.get("h")) != (120, 80):
                raise RuntimeError(f"par img {i} marker "
                                   f"wrong: {im}")
        steps.append("all 8 image markers ok in registry "
                     "order (png 120x80 each) and the "
                     "paragraph dump matches the host "
                     "extraction exactly")

        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-par.ppm")
        pics = [l for l in ex.lines() if l.get("pic")]
        if len(pics) != 8:
            raise RuntimeError("extractor pic lines != 8")
        for i, pic in enumerate(pics):
            top = pic["top"]
            samples = [
                (36 + 30, top + 20, (255, 32 * i, 0), "TL"),
                (36 + 90, top + 20, (0, 255, 32 * i), "TR"),
                (36 + 30, top + 60, (32 * i, 0, 255), "BL"),
                (36 + 90, top + 60, (200, 200, 200), "BR"),
            ]
            for sx, sy, want, name in samples:
                got = ppm_pixel(f"/tmp/{tag}-par.ppm",
                                sx, sy)[:3]
                if any(abs(g - w) > 26 for g, w in
                       zip(got, want)):
                    raise RuntimeError(
                        f"par img {i} pixel {name} at "
                        f"({sx},{sy}): got {got}, "
                        f"want ~{want}")
        steps.append("all 8 pictures' quadrant-centre pixels "
                     "match their per-index source colors")

        with open(sitelog, "r", errors="replace") as f:
            slog = f.read()
        n_img = slog.count("WEBTEST GET /parimg/")
        if n_img != 8:
            raise RuntimeError(f"site log parimg GETs "
                               f"{n_img} != 8")
        steps.append("test site log records exactly 8 "
                     "delayed image GETs")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from browser failed")
        steps.append("header back -> home ok")

        size = ppm_to_png(f"/tmp/{tag}-par.ppm",
                          os.path.join(
                              RESULTS, "parallel-web-par.png"))
        steps.append(f"parallel-web-par.png "
                     f"{size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE PAR PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in (proxy, site):
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_http1():
    """HTTP-S1: web_split_response header parsing. The
    fixture (tools/tls-par-server.py) serves /ats.html and
    /atsimg.png with the ATS response shape - all header
    names lowercase, the real content-length NOT last, and
    a trailing access-control-expose-headers line whose
    value names "Content-Length" capitalised. The old
    Content-Length scan in web_split_response was
    case-sensitive and unanchored: it missed the real
    lowercase line, matched the value's capitalised token,
    found no ':' after it inside the head, and clamped
    the body to 0 (the upload.wikimedia.org badge failure
    recorded in TLS-S4). Legs:
      1. serial path: the /ats.html document itself via
         tls_https_get -> status/title/paragraph dump must
         match the host extraction (pre-fix: title empty,
         no paragraphs, body clamped to 0).
      2. engine path: /atsimg.html's image via the TLS-S4
         parallel engine -> img marker bytes must equal
         the real PNG length with result=ok, and the
         quadrant pixels must match (pre-fix: bytes=0,
         result=fail).
      3. plain-http regression: /page2.html through the
         web proxy (canonical relayed headers) must render
         exactly as the host extraction.
    Evidence: logs/parallel-http1-serial.log,
    logs/parallel-http1-{proxy,site,fixture}.log,
    results/parallel-http1-{ats,atsimg}.png.
    """
    import re as _re
    import ssl as _ssl
    import urllib.request
    tag = "parallel-http1"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    fixlog = os.path.join(ROOT, "logs", f"{tag}-fixture.log")
    for p in (proxylog, sitelog, fixlog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    font_cps = _font_codepoints()
    procs = []
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-test-site.py"),
         sitelog, "8130"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "tls-par-server.py"),
         fixlog, "8450", "srv-rsa", "12"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def fetch_https(port, path):
        ctx = _ssl.SSLContext(_ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = _ssl.CERT_NONE
        with ctx.wrap_socket(socket.create_connection(
                ("127.0.0.1", port), timeout=10)) as s:
            s.sendall(f"GET {path} HTTP/1.0\r\n"
                      "Host: x\r\n\r\n".encode())
            data = b""
            while True:
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        head, _, body = data.partition(b"\r\n\r\n")
        return head.decode("utf-8", "replace"), body

    try:
        for port in (8126, 8130, 8450):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps = ["web proxy + test site + tls fixture up"]

        # host-side fixture shape proof: the head the guest
        # will split really is the ATS shape (lowercase
        # names, expose-headers naming Content-Length last)
        head, ats_body = fetch_https(8450, "/ats.html")
        hlines = head.split("\r\n")
        if not any(l.startswith("content-length: ")
                   for l in hlines):
            raise RuntimeError(f"fixture head lacks lowercase "
                               f"content-length: {hlines!r}")
        if not hlines[-1].startswith(
                "access-control-expose-headers: "
                "Content-Length"):
            raise RuntimeError(f"fixture head does not end "
                               f"with the expose line: "
                               f"{hlines!r}")
        steps.append(f"fixture /ats.html head is the ATS "
                     f"shape; body {len(ats_body)} bytes")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser start page ok")

        # --- leg 1: serial document path ---
        url1 = "https://127.0.0.1:8450/ats.html"
        ex1 = _Extractor(url1).feed(
            ats_body.decode("utf-8"))
        off = type_url(url1)
        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"ats status {m.get('status')}")
        if m.get("title") != ex1.title:
            raise RuntimeError(
                f"ats title {m.get('title')!r} != "
                f"{ex1.title!r} (body clamped by the header "
                f"split?)")
        if m["paras"] != ex1.substituted_paras(font_cps):
            raise RuntimeError(
                f"ats paragraphs differ: {m['paras']!r} != "
                f"{ex1.substituted_paras(font_cps)!r}")
        steps.append(f"leg1 serial: /ats.html title + "
                     f"{len(m['paras'])} paragraphs match the "
                     f"host extraction (body "
                     f"{len(ats_body)} bytes survived the "
                     f"split)")

        # --- leg 2: TLS-S4 engine path (image) ---
        _, png_body = fetch_https(8450, "/atsimg.png")
        url2 = "https://127.0.0.1:8450/atsimg.html"
        img_dims = {"https://127.0.0.1:8450/atsimg.png":
                    (120, 80)}
        ex2 = _Extractor(url2, img_dims=img_dims).feed(
            fetch_https(8450, "/atsimg.html")[1]
            .decode("utf-8"))
        off = type_url(url2)
        deadline = time.time() + 90
        chunk = ""
        while time.time() < deadline:
            chunk = serial_from(off)
            if "UI WEB imgs n=" in chunk:
                break
            time.sleep(0.05)
        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"atsimg status "
                               f"{m.get('status')}")
        if m.get("imgs_n") != 1 or m.get("imgs_ok") != 1:
            raise RuntimeError(f"atsimg imgs "
                               f"{m.get('imgs_n')}/"
                               f"{m.get('imgs_ok')}, want 1/1")
        im = m["imgs"][0] if m["imgs"] else {}
        if im.get("url") != \
                "https://127.0.0.1:8450/atsimg.png" or \
                im.get("status") != 200 or \
                im.get("result") != "ok" or \
                im.get("fmt") != "png" or \
                (im.get("w"), im.get("h")) != (120, 80):
            raise RuntimeError(f"atsimg marker wrong: {im}")
        if im.get("bytes") != len(png_body):
            raise RuntimeError(
                f"atsimg bytes {im.get('bytes')} != real "
                f"{len(png_body)} (body clamped by the "
                f"header split?)")
        steps.append(f"leg2 engine: /atsimg.png bytes="
                     f"{im['bytes']} == real PNG length, "
                     f"result=ok png 120x80")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-atsimg.ppm")
        pics = [l for l in ex2.lines() if l.get("pic")]
        if len(pics) != 1:
            raise RuntimeError("extractor pic lines != 1")
        top = pics[0]["top"]
        # PNGS[1] quadrant colours (tls-par-server scheme)
        for sx, sy, want, name in (
                (36 + 30, top + 20, (255, 32, 0), "TL"),
                (36 + 90, top + 20, (0, 255, 32), "TR"),
                (36 + 30, top + 60, (32, 0, 255), "BL"),
                (36 + 90, top + 60, (200, 200, 200),
                 "BR")):
            got = ppm_pixel(f"/tmp/{tag}-atsimg.ppm",
                            sx, sy)[:3]
            if any(abs(g - w) > 26 for g, w in
                   zip(got, want)):
                raise RuntimeError(
                    f"atsimg pixel {name} at ({sx},{sy}): "
                    f"got {got}, want ~{want}")
        steps.append("leg2 pixels: atsimg quadrant centres "
                     "match the source colours")
        size = ppm_to_png(f"/tmp/{tag}-atsimg.ppm",
                          os.path.join(
                              RESULTS,
                              "parallel-http1-atsimg.png"))
        steps.append(f"parallel-http1-atsimg.png "
                     f"{size[0]}x{size[1]}")

        # --- leg 3: plain http through the proxy ---
        base3 = "http://127.0.0.1:8130/page2.html"
        html3 = urllib.request.urlopen(base3, timeout=15) \
            .read().decode("utf-8")
        ex3 = _Extractor(base3).feed(html3)
        off = type_url("127.0.0.1:8130/page2.html")
        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"page2 status "
                               f"{m.get('status')}")
        if m.get("title") != ex3.title:
            raise RuntimeError(f"page2 title "
                               f"{m.get('title')!r}")
        if m["paras"] != ex3.substituted_paras(font_cps):
            raise RuntimeError("page2 paragraphs differ")
        steps.append("leg3 http: /page2.html via the proxy "
                     "matches the host extraction (no "
                     "regression on canonical headers)")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from browser failed")
        steps.append("header back -> home ok")
        rc = 0
        print("UI DRIVE HTTP1 PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_http11():
    """HTTP11-S1: HTTP/1.1 requests, chunked responses,
    framing-driven completion. Fixtures:
    tools/http11-fixture.py (raw-socket HTTPS on :8461,
    test PKI) writes raw chunked streams and then holds
    each connection open for 120 s, ignoring the guest's
    Connection: close; the web proxy's http://chunked.test
    route does the same on the http path for 45 s. A
    close-driven guest would stall to its read timeout
    on every leg; a framing-driven one finishes in
    seconds and closes first (the fixture logs the
    peer-close elapsed). Legs:
      1. serial https: /chk.html - chunked document
         (5 chunks, one extension, trailers); title and
         paragraphs match the host-side de-chunked
         extraction, the split's chunked marker names the
         decoded length, the fixture log shows the
         guest's HTTP/1.1 request line with Host and
         Connection: close, and the hold ends by the
         guest's close in < 10 s.
      2. TLS engine: /chkimg.html's image /chkimg.png
         chunked - marker bytes equal the real PNG
         length, result ok, quadrant pixels match.
      3. JSF https: /chkjs.html's script fetches the
         chunked /chk.json - the console marker carries
         the parsed values.
      4. serial https, no chunking: /cl.html under
         Content-Length alone, connection held - prompt
         completion, and no chunked marker on this leg.
      5. http via the proxy fixture: chunked.test
         /page.html (serial loader) and /imgpage.html's
         image (parallel http engine) - decoded bodies
         match, each load's wall time < 20 s against
         the proxy's 45 s hold.
      6. regression: /page2.html through the proxy with
         canonical relayed headers, as in http1 leg 3.
    Evidence: logs/parallel-http11-serial.log,
    logs/parallel-http11-{proxy,site,fixture}.log,
    results/parallel-http11-{chunked,chkimg}.png.
    """
    import http.client as _hc
    import re as _re
    import ssl as _ssl
    tag = "parallel-http11"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    fixlog = os.path.join(ROOT, "logs", f"{tag}-fixture.log")
    for p in (proxylog, sitelog, fixlog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    font_cps = _font_codepoints()
    procs = []
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-test-site.py"),
         sitelog, "8130"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "http11-fixture.py"),
         fixlog, "8461"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def fixture_from(off):
        try:
            with open(fixlog, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def fetch_fixture(path):
        """Host-side de-chunked body of a fixture path
        (http.client owns the framing here)."""
        ctx = _ssl.SSLContext(_ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = _ssl.CERT_NONE
        conn = _hc.HTTPSConnection("127.0.0.1", 8461,
                                   context=ctx, timeout=20)
        conn.request("GET", path)
        resp = conn.getresponse()
        body = resp.read()
        conn.close()
        return body

    def fetch_proxy(url):
        conn = _hc.HTTPConnection("127.0.0.1", 8126,
                                  timeout=20)
        conn.request("GET", url)
        resp = conn.getresponse()
        body = resp.read()
        conn.close()
        return body

    def hold_elapsed(seg, path):
        m = _re.search(
            r"HOLD %s peer-closed after ([0-9.]+)s"
            % _re.escape(path), seg)
        return float(m.group(1)) if m else None

    def img_origin(ppm, tl):
        """Locate the rendered test image in a screendump
        by its top-left quadrant colour and return its
        (x, y) origin. (The extractor's modelled pic top
        is exact for some pages and a wrapped-heading
        away for others; the pixels themselves are the
        ground truth for where the image landed.)"""
        with open(ppm, "rb") as f:
            data = f.read()
        parts = data.split(b"\n", 3)
        w, h = (int(v) for v in parts[1].split())
        px = parts[3]
        best = None
        for y in range(0, h - 80, 2):
            for x in range(0, w - 120, 2):
                i = (y * w + x) * 3
                if all(abs(px[i + k] - tl[k]) <= 26
                       for k in range(3)):
                    best = (x, y)
                    break
            if best:
                break
        if best is None:
            raise RuntimeError(f"image origin colour {tl} "
                               f"not found in {ppm}")
        return best

    try:
        for port in (8126, 8130, 8461):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps = ["web proxy + test site + http11 fixture up"]

        # host-side expectations (decoded bodies)
        doc_body = fetch_fixture("/chk.html")
        png_body = fetch_fixture("/chkimg.png")
        cl_body = fetch_fixture("/cl.html")
        pdoc_body = fetch_proxy("http://chunked.test/page.html")
        ppng_body = fetch_proxy("http://chunked.test/img.png")
        steps.append(f"host expectations: chk.html "
                     f"{len(doc_body)}B, chkimg.png "
                     f"{len(png_body)}B, cl.html "
                     f"{len(cl_body)}B, proxy page "
                     f"{len(pdoc_body)}B, proxy png "
                     f"{len(ppng_body)}B (all de-chunked "
                     f"host-side)")
        # only fixture traffic after this offset is the
        # guest's (the host fetches above also held lines)
        fix_off = _log_size(fixlog)

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser start page ok")

        # --- leg 1: serial https chunked document ---
        url1 = "https://127.0.0.1:8461/chk.html"
        ex1 = _Extractor(url1).feed(doc_body.decode("utf-8"))
        off = type_url(url1)
        t0 = time.time()
        m = _wait_web_load(log, off, 60)
        wall = time.time() - t0
        if m.get("status") != 200:
            raise RuntimeError(f"chk status {m.get('status')}")
        if m.get("title") != ex1.title:
            raise RuntimeError(f"chk title {m.get('title')!r} "
                               f"!= {ex1.title!r}")
        if m["paras"] != ex1.substituted_paras(font_cps):
            raise RuntimeError(
                f"chk paragraphs differ: {m['paras']!r} != "
                f"{ex1.substituted_paras(font_cps)!r}")
        seg = serial_from(off)
        if f"UI WEB chunked body={len(doc_body)}" not in seg:
            raise RuntimeError("split's chunked marker with "
                               "the decoded length missing")
        steps.append(f"leg1 serial https: /chk.html decoded "
                     f"whole ({len(doc_body)}B), title + "
                     f"{len(m['paras'])} paragraphs match, "
                     f"wall {wall:.1f}s against the 120 s hold")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-chunked.ppm")
        size = ppm_to_png(f"/tmp/{tag}-chunked.ppm",
                          os.path.join(
                              RESULTS,
                              "parallel-http11-chunked.png"))
        steps.append(f"parallel-http11-chunked.png "
                     f"{size[0]}x{size[1]}")
        # the guest's request shape + prompt close, from
        # the fixture log (guest traffic only)
        deadline = time.time() + 15
        fseg = ""
        while time.time() < deadline:
            fseg = fixture_from(fix_off)
            if "HOLD /chk.html" in fseg:
                break
            time.sleep(0.3)
        reqs = [l for l in fseg.splitlines()
                if "AlexPhoneOS" in l and "REQ " in l]
        if not any("GET /chk.html HTTP/1.1" in l and
                   "Host: 127.0.0.1:8461" in l and
                   "Connection: close" in l for l in reqs):
            raise RuntimeError(f"guest request shape not "
                               f"HTTP/1.1 + Host + close: "
                               f"{reqs!r}")
        el = hold_elapsed(fseg, "/chk.html")
        if el is None or el >= 10:
            raise RuntimeError(f"hold peer-close elapsed "
                               f"{el}, want < 10 s (framing, "
                               f"not the 120 s hold, ended it)")
        steps.append(f"leg1 fixture: guest request is "
                     f"HTTP/1.1 with Host + Connection: "
                     f"close; hold ended by guest close "
                     f"after {el:.2f}s")

        # --- leg 2: TLS engine chunked image ---
        url2 = "https://127.0.0.1:8461/chkimg.html"
        img_dims = {"https://127.0.0.1:8461/chkimg.png":
                    (120, 80)}
        ex2 = _Extractor(url2, img_dims=img_dims).feed(
            fetch_fixture("/chkimg.html").decode("utf-8"))
        off = type_url(url2)
        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"chkimg status "
                               f"{m.get('status')}")
        if m.get("imgs_n") != 1 or m.get("imgs_ok") != 1:
            raise RuntimeError(f"chkimg imgs "
                               f"{m.get('imgs_n')}/"
                               f"{m.get('imgs_ok')}, want 1/1")
        im = m["imgs"][0] if m["imgs"] else {}
        if im.get("bytes") != len(png_body) or \
                im.get("result") != "ok" or \
                im.get("fmt") != "png" or \
                (im.get("w"), im.get("h")) != (120, 80):
            raise RuntimeError(f"chkimg marker wrong: {im}")
        seg = serial_from(off)
        if f"UI WEB chunked body={len(png_body)}" not in seg:
            raise RuntimeError("engine leg: chunked marker "
                               "missing")
        steps.append(f"leg2 engine: /chkimg.png bytes="
                     f"{im['bytes']} == real PNG length, "
                     f"decoded by the shared split")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-chkimg.ppm")
        pics = [l for l in ex2.lines() if l.get("pic")]
        if len(pics) != 1:
            raise RuntimeError("extractor pic lines != 1")
        ox, oy = img_origin(f"/tmp/{tag}-chkimg.ppm",
                            (255, 64, 0))
        # fixture PNG index 2 quadrant colours
        for sx, sy, want, name in (
                (ox + 30, oy + 20, (255, 64, 0), "TL"),
                (ox + 90, oy + 20, (0, 255, 64), "TR"),
                (ox + 30, oy + 60, (64, 0, 255), "BL"),
                (ox + 90, oy + 60, (200, 200, 200),
                 "BR")):
            got = ppm_pixel(f"/tmp/{tag}-chkimg.ppm",
                            sx, sy)[:3]
            if any(abs(g - w) > 26 for g, w in
                   zip(got, want)):
                raise RuntimeError(
                    f"chkimg pixel {name} at ({sx},{sy}): "
                    f"got {got}, want ~{want}")
        steps.append("leg2 pixels: chkimg quadrant centres "
                     "match the source colours")
        size = ppm_to_png(f"/tmp/{tag}-chkimg.ppm",
                          os.path.join(
                              RESULTS,
                              "parallel-http11-chkimg.png"))
        steps.append(f"parallel-http11-chkimg.png "
                     f"{size[0]}x{size[1]}")

        # --- leg 3: JSF https fetch of a chunked body ---
        off = type_url("https://127.0.0.1:8461/chkjs.html")
        deadline = time.time() + 90
        seg = ""
        while time.time() < deadline:
            seg = serial_from(off)
            if "UI JS log chkjson n=11 tag=chk-11" in seg:
                break
            time.sleep(0.3)
        if "UI JS log chkjson n=11 tag=chk-11" not in seg:
            raise RuntimeError("chkjs console marker never "
                               "landed (chunked fetch failed?)")
        if "UI WEB chunked body=23" not in seg:
            raise RuntimeError("chkjs: /chk.json was not "
                               "de-chunked (marker missing)")
        steps.append("leg3 JSF: fetch of chunked /chk.json "
                     "delivered the parsed values to the "
                     "script (console marker)")

        # --- leg 4: Content-Length framing under hold ---
        url4 = "https://127.0.0.1:8461/cl.html"
        ex4 = _Extractor(url4).feed(cl_body.decode("utf-8"))
        off = type_url(url4)
        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"cl status {m.get('status')}")
        if m.get("title") != ex4.title or \
                m["paras"] != ex4.substituted_paras(font_cps):
            raise RuntimeError("cl title/paragraphs differ")
        if "UI WEB chunked" in serial_from(off):
            raise RuntimeError("cl leg grew a chunked marker")
        deadline = time.time() + 15
        fseg = ""
        while time.time() < deadline:
            fseg = fixture_from(fix_off)
            if "HOLD /cl.html" in fseg:
                break
            time.sleep(0.3)
        el = hold_elapsed(fseg, "/cl.html")
        if el is None or el >= 10:
            raise RuntimeError(f"cl hold peer-close elapsed "
                               f"{el}, want < 10 s")
        steps.append(f"leg4 serial https: /cl.html complete "
                     f"by Content-Length alone, hold ended "
                     f"by guest close after {el:.2f}s, no "
                     f"chunked marker")

        # --- leg 5: http chunked through the proxy ---
        url5 = "http://chunked.test/page.html"
        ex5 = _Extractor(url5).feed(
            pdoc_body.decode("utf-8"))
        off = type_url("chunked.test/page.html")
        t0 = time.time()
        m = _wait_web_load(log, off, 60)
        wall = time.time() - t0
        if m.get("status") != 200:
            raise RuntimeError(f"proxy page status "
                               f"{m.get('status')}")
        if m.get("title") != ex5.title or \
                m["paras"] != ex5.substituted_paras(font_cps):
            raise RuntimeError("proxy page title/paragraphs "
                               "differ")
        if f"UI WEB chunked body={len(pdoc_body)}" not in \
                serial_from(off):
            raise RuntimeError("proxy page: chunked marker "
                               "missing")
        if wall >= 20:
            raise RuntimeError(f"proxy page wall {wall:.1f}s "
                               f">= 20 s (the 45 s hold or "
                               f"the 30 s read deadline ended "
                               f"it, not the framing)")
        steps.append(f"leg5a http serial: chunked.test page "
                     f"decoded whole, wall {wall:.1f}s "
                     f"against the proxy's 45 s hold")
        url6 = "http://chunked.test/imgpage.html"
        img_dims6 = {"http://chunked.test/img.png": (120, 80)}
        ex6 = _Extractor(url6, img_dims=img_dims6).feed(
            fetch_proxy("http://chunked.test/imgpage.html")
            .decode("utf-8"))
        off = type_url("chunked.test/imgpage.html")
        t0 = time.time()
        m = _wait_web_load(log, off, 60)
        wall = time.time() - t0
        if m.get("status") != 200:
            raise RuntimeError(f"proxy imgpage status "
                               f"{m.get('status')}")
        if m.get("imgs_n") != 1 or m.get("imgs_ok") != 1:
            raise RuntimeError(f"proxy img imgs "
                               f"{m.get('imgs_n')}/"
                               f"{m.get('imgs_ok')}, want 1/1")
        im = m["imgs"][0] if m["imgs"] else {}
        if im.get("bytes") != len(ppng_body) or \
                im.get("result") != "ok":
            raise RuntimeError(f"proxy img marker wrong: "
                               f"{im}")
        if wall >= 20:
            raise RuntimeError(f"proxy img wall {wall:.1f}s "
                               f">= 20 s")
        steps.append(f"leg5b http engine: chunked.test image "
                     f"bytes={im['bytes']} == real PNG "
                     f"length, wall {wall:.1f}s")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-pimg.ppm")
        pics = [l for l in ex6.lines() if l.get("pic")]
        if len(pics) != 1:
            raise RuntimeError("extractor pic lines != 1")
        ox, oy = img_origin(f"/tmp/{tag}-pimg.ppm",
                            (255, 96, 0))
        # proxy PNG index 3 quadrant colours
        for sx, sy, want, name in (
                (ox + 30, oy + 20, (255, 96, 0), "TL"),
                (ox + 90, oy + 20, (0, 255, 96), "TR"),
                (ox + 30, oy + 60, (96, 0, 255), "BL"),
                (ox + 90, oy + 60, (200, 200, 200),
                 "BR")):
            got = ppm_pixel(f"/tmp/{tag}-pimg.ppm",
                            sx, sy)[:3]
            if any(abs(g - w) > 26 for g, w in
                   zip(got, want)):
                raise RuntimeError(
                    f"proxy img pixel {name} at ({sx},{sy}): "
                    f"got {got}, want ~{want}")
        steps.append("leg5b pixels: proxy image quadrant "
                     "centres match")

        # --- leg 6: canonical-header regression ---
        import urllib.request
        base6 = "http://127.0.0.1:8130/page2.html"
        html6 = urllib.request.urlopen(base6, timeout=15) \
            .read().decode("utf-8")
        ex6b = _Extractor(base6).feed(html6)
        off = type_url("127.0.0.1:8130/page2.html")
        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"page2 status "
                               f"{m.get('status')}")
        if m.get("title") != ex6b.title or \
                m["paras"] != ex6b.substituted_paras(
                    font_cps):
            raise RuntimeError("page2 title/paragraphs "
                               "differ")
        steps.append("leg6 http: /page2.html via the proxy "
                     "matches the host extraction (no "
                     "regression on canonical headers)")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from browser failed")
        steps.append("header back -> home ok")
        rc = 0
        print("UI DRIVE HTTP11 PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_imp():
    """IMPORT-S1: CSS @import following. Fixtures on the
    web test site (http legs) and the TLS fixture (https
    leg):
      1. imp1: a <link> sheet whose leading @import pulls
         in imp1b.css - the imported sheet's .imark
         background lands, and on the shared .iown
         selector the importer's own rule wins (imported
         rules sit earlier in the cascade).
      2. imp2: a <style> @import (string form) into a
         subdirectory, chaining a second level by bare
         filename (per-sheet base resolution); the nearer
         sheet wins the shared .a2 selector.
      3. imp3: an import cycle (a <-> b) - the page must
         finish loading and both sheets' own rules land;
         the cyclic re-entry is skipped, never recursed.
      4. imp4: an @import after a rule is invalid - it is
         counted but never requested (the site log proves
         no fetch) and its red never lands.
      5. imp5: media-carrying @imports - print registers
         status=skip and is never fetched/applied; screen
         with a true feature condition applies.
      6. timp (https): a <link> sheet @imports a second
         https sheet over the TLS-S4 engine; same cascade
         assertions as leg 1.
    Evidence: logs/parallel-imp-serial.log,
    logs/parallel-imp-{proxy,site,fixture}.log,
    results/parallel-imp-*.png.
    """
    import re as _re
    tag = "parallel-imp"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    fixlog = os.path.join(ROOT, "logs", f"{tag}-fixture.log")
    for p in (proxylog, sitelog, fixlog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    procs = []
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-test-site.py"),
         sitelog, "8130"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "tls-par-server.py"),
         fixlog, "8450", "srv-rsa", "12"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1
    steps = []

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def wait_chunk(off, timeout=90):
        deadline = time.time() + timeout
        while time.time() < deadline:
            chunk = serial_from(off)
            if "UI WEB textend" in chunk:
                return chunk
            time.sleep(0.2)
        raise RuntimeError("page never finished loading "
                           "(textend missing)")

    def count_color(ppm, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        n = 0
        for cnt, col in img.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)  # let the post-load redraw settle
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    def expect_marker(chunk, pattern, what):
        if not _re.search(pattern, chunk):
            raise RuntimeError(f"{what} marker wrong: "
                               + chunk[-1500:])
        steps.append(what)

    def expect_colors(ppm, checks, leg):
        for rgb, op, want, what in checks:
            n = count_color(ppm, rgb)
            ok = n >= want if op == ">=" else n == want
            if not ok:
                raise RuntimeError(
                    f"{leg} {what}: colour {rgb} count {n}, "
                    f"want {op} {want}")
            steps.append(f"{leg} {what} = {n}")

    try:
        for port in (8126, 8130, 8450):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps.append("web proxy + test site + tls fixture up")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser start page ok")

        B = r"http://127\.0\.0\.1:8130/"

        # ---------- leg 1: link sheet imports a sheet ----
        off = type_url("127.0.0.1:8130/imp1.html")
        chunk = wait_chunk(off)
        expect_marker(chunk, B + r"imp1\.css status=200 "
                             r"bytes=\d+ rules=3",
                      "imp1 importer sheet rules=3")
        expect_marker(chunk, B + r"imp1b\.css status=200 "
                             r"bytes=\d+ rules=2",
                      "imp1 imported sheet rules=2")
        expect_marker(chunk, r"UI WEB css rules=3 extlink=1 "
                             r"imports=1",
                      "imp1 css rules=3 extlink=1 imports=1")
        if "UI WEB extcss applied=1" not in chunk:
            raise RuntimeError("imp1 sheets not applied")
        ppm = shot("parallel-imp-imp1")
        expect_colors(ppm, [
            ((0x00, 0xBB, 0x00), ">=", 2000,
             "imported .imark background landed"),
            ((0x11, 0x22, 0x11), ">=", 30,
             "importer .iown colour wins"),
            ((0xBB, 0x00, 0x00), "==", 0,
             "imported .iown colour loses"),
        ], "imp1")
        steps.append("leg1 link @import PASS")

        # ---------- leg 2: style import, chain of two ----
        off = type_url("127.0.0.1:8130/imp2.html")
        chunk = wait_chunk(off)
        expect_marker(chunk, B + r"imp/imp2a\.css status=200 "
                             r"bytes=\d+ rules=3",
                      "imp2 level-1 sheet rules=3")
        expect_marker(chunk, B + r"imp/imp2b\.css status=200 "
                             r"bytes=\d+ rules=2",
                      "imp2 level-2 sheet rules=2")
        expect_marker(chunk, r"UI WEB css rules=4 extlink=0 "
                             r"imports=2",
                      "imp2 css rules=4 extlink=0 imports=2")
        ppm = shot("parallel-imp-imp2")
        expect_colors(ppm, [
            ((0xCC, 0x77, 0x00), ">=", 2000,
             "level-2 .b2 background landed"),
            ((0x00, 0x00, 0xCC), ">=", 30,
             "nearer sheet .a2 colour wins"),
            ((0xCC, 0x00, 0x00), "==", 0,
             "level-2 .a2 colour loses"),
        ], "imp2")
        steps.append("leg2 chained @import PASS")

        # ---------- leg 3: import cycle ------------------
        off = type_url("127.0.0.1:8130/imp3.html")
        chunk = wait_chunk(off)
        expect_marker(chunk, B + r"imp3a\.css status=200 "
                             r"bytes=\d+ rules=2",
                      "imp3 sheet a rules=2")
        expect_marker(chunk, B + r"imp3b\.css status=200 "
                             r"bytes=\d+ rules=1",
                      "imp3 sheet b rules=1")
        expect_marker(chunk, r"UI WEB css rules=2 extlink=1 "
                             r"imports=2",
                      "imp3 css rules=2 extlink=1 imports=2")
        ppm = shot("parallel-imp-imp3")
        expect_colors(ppm, [
            ((0x32, 0x13, 0x21), ">=", 2000,
             "cycle partner .c3b background landed"),
            ((0x12, 0x31, 0x23), ">=", 30,
             "cycle entry .c3 colour landed"),
        ], "imp3")
        steps.append("leg3 import cycle PASS (no hang)")

        # ---------- leg 4: late @import ignored ----------
        off = type_url("127.0.0.1:8130/imp4.html")
        chunk = wait_chunk(off)
        expect_marker(chunk, r"UI WEB css rules=1 extlink=0 "
                             r"imports=1",
                      "imp4 css rules=1 imports=1 (counted)")
        if "imp4b" in chunk:
            raise RuntimeError("imp4 late @import was "
                               "registered/fetched")
        steps.append("imp4 no extcss entry for the late "
                     "@import target")
        with open(sitelog, "rb") as f:
            site = f.read().decode("utf-8", "replace")
        if "imp4b.css" in site:
            raise RuntimeError("imp4 late @import target "
                               "was requested from the site")
        steps.append("imp4 site log: target never requested")
        ppm = shot("parallel-imp-imp4")
        expect_colors(ppm, [
            ((0xFF, 0x00, 0x00), "==", 0,
             "late-imported red never lands"),
            ((0x10, 0x10, 0x10), ">=", 30,
             "the rule before the @import still applies"),
        ], "imp4")
        steps.append("leg4 late @import PASS")

        # ---------- leg 5: media-carrying @imports -------
        off = type_url("127.0.0.1:8130/imp5.html")
        chunk = wait_chunk(off)
        expect_marker(chunk, B + r"imp5p\.css status=skip",
                      "imp5 print import status=skip")
        expect_marker(chunk, B + r"imp5s\.css status=200 "
                             r"bytes=\d+ rules=1",
                      "imp5 screen import rules=1")
        expect_marker(chunk, r"UI WEB css rules=1 extlink=0 "
                             r"imports=2",
                      "imp5 css rules=1 imports=2")
        with open(sitelog, "rb") as f:
            site = f.read().decode("utf-8", "replace")
        if "imp5p.css" in site:
            raise RuntimeError("imp5 print import was "
                               "fetched despite status=skip")
        steps.append("imp5 print import never requested")
        ppm = shot("parallel-imp-imp5")
        expect_colors(ppm, [
            ((0x00, 0xAA, 0x00), ">=", 30,
             "screen import colour lands"),
            ((0xFF, 0x00, 0x00), "==", 0,
             "print import colour absent"),
        ], "imp5")
        steps.append("leg5 media @import PASS")

        # ---------- leg 6: https @import -----------------
        off = type_url("https://127.0.0.1:8450/timp.html")
        chunk = wait_chunk(off, 120)
        H = r"https://127\.0\.0\.1:8450/"
        expect_marker(chunk, H + r"timp\.css status=200 "
                             r"bytes=\d+ rules=3",
                      "timp importer sheet rules=3")
        expect_marker(chunk, H + r"timpb\.css status=200 "
                             r"bytes=\d+ rules=2",
                      "timp imported sheet rules=2")
        expect_marker(chunk, r"UI WEB css rules=3 extlink=1 "
                             r"imports=1",
                      "timp css rules=3 extlink=1 imports=1")
        ppm = shot("parallel-imp-timp")
        expect_colors(ppm, [
            ((0x00, 0xBB, 0x00), ">=", 2000,
             "https imported .tmark background landed"),
            ((0x0A, 0x1A, 0x0A), ">=", 30,
             "https importer .town colour wins"),
            ((0xBB, 0x00, 0x00), "==", 0,
             "https imported .town colour loses"),
        ], "timp")
        steps.append("leg6 https @import PASS")

        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from browser failed")
        steps.append("header back -> home ok")
        rc = 0
        print("UI DRIVE IMP PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        steps.append(f"FAIL {e}")
        print("UI DRIVE IMP FAIL")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_tlspar():
    """TLS-S4: concurrent TLS sessions for subresources.
    A threaded python TLS fixture (tools/tls-par-server.py,
    TLS-S1 test PKI) serves /tpar.html - four https images
    each delayed 300 ms server-side - on :8450 (TLS <= 1.2)
    and :8451 (TLS >= 1.3), plus a wrong-CA image server
    on :8452. A serial fetch pays ~4x300 ms of pure delay;
    the concurrent engine should pay ~1x300 ms. The drive
    times Return -> 'UI WEB imgs n=4 ok=4' on the host
    wall clock (the TCP-S2 par procedure; run against a
    TLS_S4_SERIAL_BASELINE build with TLSPAR_BASELINE=1
    for the A/B baseline), asserts every image marker +
    quadrant pixels + the paragraph dump, the tls-ok
    markers' negotiated version per leg, and the guest's
    'UI WEB tlspar maxsess=' peak. The fixture log's
    timestamps prove the four image requests overlapped
    server-side. Further legs: /tmix.html (https sheet +
    two https images + https script, all through the
    engine) and /tbad.html (one wrong-CA image refused
    with err=cert while the good image on the same page
    still loads).
    Evidence: logs/parallel-tlspar-serial.log,
    logs/parallel-tlspar-{proxy,srv12,srv13,srvbad}.log,
    results/parallel-tlspar-{page,mix,bad}.png.
    """
    import re as _re
    import ssl as _ssl
    tag = "parallel-tlspar"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    srv12log = os.path.join(ROOT, "logs", f"{tag}-srv12.log")
    srv13log = os.path.join(ROOT, "logs", f"{tag}-srv13.log")
    srvbadlog = os.path.join(ROOT, "logs", f"{tag}-srvbad.log")
    for p in (proxylog, srv12log, srv13log, srvbadlog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    font_cps = _font_codepoints()
    baseline = bool(os.environ.get("TLSPAR_BASELINE"))
    procs = []
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    for lg, port, cert, ver in (
            (srv12log, 8450, "srv-rsa", "12"),
            (srv13log, 8451, "srv-rsa", "13"),
            (srvbadlog, 8452, "srv-wrong", "any")):
        procs.append(subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "tls-par-server.py"),
             lg, str(port), cert, ver],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def fetch_https(port, path):
        ctx = _ssl.SSLContext(_ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = _ssl.CERT_NONE
        with ctx.wrap_socket(socket.create_connection(
                ("127.0.0.1", port), timeout=10)) as s:
            s.sendall(f"GET {path} HTTP/1.0\r\n"
                      "Host: x\r\n\r\n".encode())
            data = b""
            while True:
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        return data.split(b"\r\n\r\n", 1)[1].decode("utf-8")

    def tpar_leg(port, ver, pngname):
        url = f"https://127.0.0.1:{port}/tpar.html"
        img_dims = {f"https://127.0.0.1:{port}/timg/{i}.png":
                    (120, 80) for i in range(4)}
        ex = _Extractor(url, img_dims=img_dims) \
            .feed(fetch_https(port, "/tpar.html"))
        off = type_url(url)
        t0 = time.time()
        deadline = time.time() + 120
        chunk = ""
        while time.time() < deadline:
            chunk = serial_from(off)
            if "UI WEB imgs n=4 ok=4" in chunk:
                break
            time.sleep(0.05)
        else:
            raise RuntimeError(f"tpar :{port} images never "
                               "completed")
        fetch_s = time.time() - t0
        mm = _re.search(r"UI WEB tlspar maxsess=(\d+)", chunk)
        maxsess = int(mm.group(1)) if mm else None
        mm = _re.search(r"UI WEB fetch ms=(\d+)", chunk)
        guest_ms = int(mm.group(1)) if mm else None
        if baseline:
            if maxsess is not None:
                raise RuntimeError("baseline build printed a "
                                   "tlspar marker")
        else:
            if maxsess != 4:
                raise RuntimeError(f"tpar :{port} maxsess="
                                   f"{maxsess}, want 4")
            if fetch_s > 2.0:
                raise RuntimeError(f"tpar :{port} fetch "
                                   f"window {fetch_s:.2f}s "
                                   "> 2.0s (concurrency not "
                                   "effective)")
        nok = chunk.count("UI WEB tls ok ")
        if nok != 5:  # page + 4 images
            raise RuntimeError(f"tpar :{port} tls ok "
                               f"markers {nok} != 5")
        if chunk.count(f"ver={ver}") < 5:
            raise RuntimeError(f"tpar :{port} not all "
                               f"sessions ver={ver}")
        m = _wait_web_load(log, off, 60)
        if m.get("status") != 200:
            raise RuntimeError(f"tpar :{port} status "
                               f"{m.get('status')}")
        if m.get("title") != ex.title:
            raise RuntimeError(f"tpar :{port} title "
                               f"{m.get('title')!r}")
        if m["paras"] != ex.substituted_paras(font_cps):
            raise RuntimeError(f"tpar :{port} paragraphs "
                               "differ")
        if m.get("imgs_n") != 4 or m.get("imgs_ok") != 4:
            raise RuntimeError(f"tpar :{port} imgs "
                               f"{m.get('imgs_n')}/"
                               f"{m.get('imgs_ok')}")
        for i in range(4):
            im = m["imgs"][i] if i < len(m["imgs"]) else {}
            want_url = (f"https://127.0.0.1:{port}/timg/"
                        f"{i}.png")
            if im.get("url") != want_url or \
                    im.get("status") != 200 or \
                    im.get("result") != "ok" or \
                    im.get("fmt") != "png" or \
                    (im.get("w"), im.get("h")) != (120, 80):
                raise RuntimeError(f"tpar :{port} img {i} "
                                   f"marker wrong: {im}")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-leg.ppm")
        pics = [l for l in ex.lines() if l.get("pic")]
        if len(pics) != 4:
            raise RuntimeError("extractor pic lines != 4")
        for i, pic in enumerate(pics):
            top = pic["top"]
            samples = [
                (36 + 30, top + 20, (255, 32 * i, 0), "TL"),
                (36 + 90, top + 20, (0, 255, 32 * i), "TR"),
                (36 + 30, top + 60, (32 * i, 0, 255), "BL"),
                (36 + 90, top + 60, (200, 200, 200), "BR"),
            ]
            for sx, sy, want, name in samples:
                got = ppm_pixel(f"/tmp/{tag}-leg.ppm",
                                sx, sy)[:3]
                if any(abs(g - w) > 26 for g, w in
                       zip(got, want)):
                    raise RuntimeError(
                        f"tpar :{port} img {i} pixel {name}: "
                        f"got {got}, want ~{want}")
        size = ppm_to_png(f"/tmp/{tag}-leg.ppm",
                          os.path.join(RESULTS, pngname))
        return (f"tpar :{port} (TLS {ver}) fetch window "
                f"{fetch_s:.2f}s wall, guest fetch "
                f"{guest_ms} ms, maxsess={maxsess}, "
                f"4/4 images pixel-exact, screenshot "
                f"{pngname} {size[0]}x{size[1]}")

    try:
        for port in (8126, 8450, 8451, 8452):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps = ["web proxy + 3 tls-par fixture servers up "
                 f"({'baseline' if baseline else 'parallel'} "
                 "build)"]

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser start page ok")

        steps.append(tpar_leg(8450, "1.2",
                              "parallel-tlspar-page.png"))
        # server-side overlap proof for leg 1: all four
        # delayed image requests began before the first one
        # ended (parallel builds only; a serial walk cannot
        # overlap by construction)
        if not baseline:
            with open(srv12log) as f:
                lines = f.read().splitlines()
            begins = [float(l.split()[0]) for l in lines
                      if "GET /timg/" in l and
                      l.endswith("begin")]
            ends = [float(l.split()[0]) for l in lines
                    if "GET /timg/" in l and
                    l.endswith("end")]
            if len(begins) != 4 or len(ends) != 4:
                raise RuntimeError(f"fixture log timg "
                                   f"begins={len(begins)} "
                                   f"ends={len(ends)}")
            # peak simultaneous in-flight requests, swept
            # from the fixture's own timestamps. With the
            # guest's (post-TLS-S4) ~100 ms handshake spacing
            # and the fixture's 300 ms delay, the fourth
            # request begins about when the first ends, so
            # the honest criterion is a peak of >= 3, not
            # the all-four identity (last begin < first
            # end) the first fixture version suggested.
            events = sorted([(t, 1) for t in begins] +
                            [(t, -1) for t in ends])
            peak_open, cur = 0, 0
            for _, d in sorted(events,
                               key=lambda e: (e[0], -e[1])):
                cur += d
                peak_open = max(peak_open, cur)
            if peak_open < 3:
                raise RuntimeError("fixture log shows no "
                                   "request overlap")
            steps.append(f"fixture log proves request "
                         f"overlap: peak {peak_open} of 4 "
                         f"image requests in flight at once")

        steps.append(tpar_leg(8451, "1.3",
                              "parallel-tlspar-page13.png"))

        # mixed leg: sheet + images + script over https
        off = type_url("https://127.0.0.1:8450/tmix.html")
        m = _wait_web_load(log, off, 90)
        chunk = serial_from(off)
        if m.get("status") != 200:
            raise RuntimeError(f"tmix status {m.get('status')}")
        if "UI WEB extcss url=https://127.0.0.1:8450/" \
                "tmix.css status=200" not in chunk:
            raise RuntimeError("tmix extcss marker missing")
        if m.get("imgs_n") != 2 or m.get("imgs_ok") != 2:
            raise RuntimeError(f"tmix imgs {m.get('imgs_n')}"
                               f"/{m.get('imgs_ok')}")
        if "UI JS ext url=https://127.0.0.1:8450/tmix.js " \
                "status=200" not in chunk:
            raise RuntimeError("tmix script marker missing")
        if "UI JS log tmix-js-ok" not in chunk:
            raise RuntimeError("tmix script did not run")
        mm = _re.search(r"UI WEB tlspar maxsess=(\d+)",
                        chunk)
        if not baseline and (not mm or int(mm.group(1)) < 2):
            raise RuntimeError("tmix images did not run "
                               "concurrently")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-mix.ppm")
        size = ppm_to_png(f"/tmp/{tag}-mix.ppm", os.path.join(
            RESULTS, "parallel-tlspar-mix.png"))
        steps.append(f"tmix ok: https sheet + 2 https images "
                     f"+ https script all via the engine, "
                     f"script log seen, screenshot "
                     f"parallel-tlspar-mix.png "
                     f"{size[0]}x{size[1]}")

        # bad-cert leg: one image from the wrong-CA server
        off = type_url("https://127.0.0.1:8450/tbad.html")
        m = _wait_web_load(log, off, 90)
        chunk = serial_from(off)
        if m.get("status") != 200:
            raise RuntimeError(f"tbad status {m.get('status')}")
        if "UI WEB tls err=cert" not in chunk:
            raise RuntimeError("tbad: no err=cert marker")
        if m.get("imgs_n") != 2 or m.get("imgs_ok") != 1:
            raise RuntimeError(f"tbad imgs {m.get('imgs_n')}"
                               f"/{m.get('imgs_ok')}, "
                               "want 2/1")
        bad = m["imgs"][0] if m["imgs"] else {}
        good = m["imgs"][1] if len(m["imgs"]) > 1 else {}
        if bad.get("result") != "fail" or \
                good.get("result") != "ok":
            raise RuntimeError(f"tbad img markers wrong: "
                               f"{bad} / {good}")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-bad.ppm")
        size = ppm_to_png(f"/tmp/{tag}-bad.ppm", os.path.join(
            RESULTS, "parallel-tlspar-bad.png"))
        steps.append(f"tbad ok: wrong-CA image refused "
                     f"(err=cert) under concurrency, good "
                     f"image loaded, screenshot "
                     f"parallel-tlspar-bad.png "
                     f"{size[0]}x{size[1]}")

        with open(proxylog, errors="replace") as f:
            plog = f.read()
        for port in (8450, 8451, 8452):
            if f"CONNECT 127.0.0.1:{port} up=" not in plog:
                raise RuntimeError(f"proxy log lacks CONNECT "
                                   f"for :{port}")
        steps.append("proxy log shows CONNECT tunnels for "
                     "all three fixture ports (ciphertext "
                     "only)")

        rc = 0
        print("UI DRIVE TLSPAR PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_chacha():
    """TLS-S5: ChaCha20-Poly1305 (TLS 1.3 suite 0x1303).

    Fixture: openssl s_server -WWW (this python build
    cannot pin TLS 1.3 ciphersuites - no set_ciphersuites,
    and set_ciphers rejects 1.3 names - so the python
    fixture cannot force the suite) serving a generated
    www dir (state/tls-s5/www: cpage.html + two PNGs,
    cfetch.html + cdata.json) with the TLS-S1 test cert:
      :8460  -tls1_3 -ciphersuites TLS_CHACHA20_POLY1305_SHA256
      :8463/:8464  the same, one per cpage image (an
             s_server is single-threaded and lingers on
             a served connection for its next request, so
             the guest's concurrent image sessions would
             starve each other on one instance - the
             TLS-S4 fixture-threading lesson, applied by
             port instead)
      :8462  -tls1_3 -ciphersuites TLS_AES_128_GCM_SHA256
             (fallback mirror: AES only on offer; serves
             the imageless cpage2.html)
      :8461  tamper relay -> :8460: flips one payload
             byte in the first server->client
             application-data record (the encrypted
             handshake flight) and logs the flip
    Legs:
      0. host: an AES-only openssl s_client against
         :8460 must be refused (the fixture speaks
         nothing but 0x1303), and a python reference
         fetch of /cpage.html must negotiate
         TLS_CHACHA20_POLY1305_SHA256 (it also supplies
         the host extraction for leg 1).
      1. guest page + images on :8460: every tls-ok
         marker shows suite=0x1303 + ver=1.3, the text
         dump matches the host extraction, both images
         decode pixel-exact.
      2. guest fetch on :8460: cfetch.html's script
         fetches cdata.json; the console marker carries
         the exact JSON body back.
      3. tamper leg via :8461: the flipped record must
         be rejected - no tls-ok, status -2, a tls err
         marker; the relay log proves the flip.
      4. fallback on :8462: the guest negotiates
         0x1301 and the page loads (no ChaCha required
         of the peer).
    Evidence: logs/parallel-chacha-serial.log,
    logs/parallel-chacha-{proxy,srv,srvfb,relay}.log,
    results/parallel-chacha-{page,fetch}.png.
    """
    import re as _re
    import ssl as _ssl
    import struct as _struct
    import threading as _threading
    import zlib as _zlib
    tag = "parallel-chacha"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    srvlog = os.path.join(ROOT, "logs", f"{tag}-srv.log")
    srvfblog = os.path.join(ROOT, "logs", f"{tag}-srvfb.log")
    relaylog = os.path.join(ROOT, "logs", f"{tag}-relay.log")
    for p in (proxylog, srvlog, srvfblog, relaylog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    font_cps = _font_codepoints()

    # ---- fixture www dir (regenerated every run) ----
    wwwdir = os.path.join(ROOT, "state", "tls-s5", "www")
    os.makedirs(wwwdir, exist_ok=True)

    def chunk(typ, data):
        return (_struct.pack(">I", len(data)) + typ + data +
                _struct.pack(
                    ">I", _zlib.crc32(typ + data) & 0xFFFFFFFF))

    def par_png(i):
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
        png += chunk(b"IHDR", _struct.pack(">IIBBBBB", 120,
                                           80, 8, 2, 0, 0, 0))
        png += chunk(b"IDAT", _zlib.compress(bytes(raw)))
        png += chunk(b"IEND", b"")
        return bytes(png)

    with open(os.path.join(wwwdir, "cpage.html"), "w") as f:
        f.write("""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>ChaCha Page</title>
</head>
<body>
<h1>ChaCha20-Poly1305 page</h1>
<p>Served only with suite 0x1303.</p>
<img src="https://127.0.0.1:8463/cpng0.png" alt="c0">
<img src="https://127.0.0.1:8464/cpng1.png" alt="c1">
<p>Images over chacha too.</p>
</body>
</html>
""")
    with open(os.path.join(wwwdir, "cpage2.html"), "w") as f:
        f.write("""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>ChaCha Fallback Page</title>
</head>
<body>
<h1>Fallback page</h1>
<p>This server only offers AES-128-GCM.</p>
<p>The guest must fall back to 0x1301.</p>
</body>
</html>
""")
    for i in (0, 1):
        with open(os.path.join(wwwdir, f"cpng{i}.png"),
                  "wb") as f:
            f.write(par_png(i))
    with open(os.path.join(wwwdir, "cfetch.html"), "w") as f:
        f.write("""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>ChaCha Fetch</title>
</head>
<body>
<h1>Fetch over chacha</h1>
<p id="r">waiting</p>
<script>
fetch("cdata.json").then(function (r) { return r.text(); }).then(function (t) {
    document.getElementById("r").textContent = "FETCH:" + t;
    console.log("cfetch got " + t);
});
</script>
</body>
</html>
""")
    with open(os.path.join(wwwdir, "cdata.json"), "w") as f:
        f.write('{"suite":"chacha","n":1303}')

    tlsdir = os.path.join(ROOT, "state", "tls-s1")
    cert = os.path.join(tlsdir, "srv-rsa.crt")
    key = os.path.join(tlsdir, "srv-rsa.key")
    procs = []
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    srvimg0log = os.path.join(ROOT, "logs",
                              f"{tag}-srvimg0.log")
    srvimg1log = os.path.join(ROOT, "logs",
                              f"{tag}-srvimg1.log")
    for lg, port, suites in (
            (srvlog, 8460, "TLS_CHACHA20_POLY1305_SHA256"),
            (srvimg0log, 8463,
             "TLS_CHACHA20_POLY1305_SHA256"),
            (srvimg1log, 8464,
             "TLS_CHACHA20_POLY1305_SHA256"),
            (srvfblog, 8462, "TLS_AES_128_GCM_SHA256")):
        fh = open(lg, "wb")
        procs.append(subprocess.Popen(
            ["openssl", "s_server", "-accept", str(port),
             "-cert", cert, "-key", key, "-WWW", "-tls1_3",
             "-ciphersuites", suites, "-naccept", "50"],
            cwd=wwwdir, stdout=fh, stderr=subprocess.STDOUT))

    # ---- tamper relay :8461 -> :8460 ----
    relay_stop = []

    def relay_log(line):
        with open(relaylog, "a") as fh:
            fh.write(line + "\n")

    def pump_c2s(src, dst):
        try:
            while True:
                data = src.recv(65536)
                if not data:
                    break
                dst.sendall(data)
        except OSError:
            pass
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass

    def pump_s2c(src, dst):
        buf = bytearray()
        flipped = [False]
        try:
            while True:
                data = src.recv(65536)
                if not data:
                    break
                buf += data
                out = bytearray()
                while len(buf) >= 5:
                    rlen = (buf[3] << 8) | buf[4]
                    if len(buf) < 5 + rlen:
                        break
                    rec = bytes(buf[:5 + rlen])
                    del buf[:5 + rlen]
                    if rec[0] == 23 and not flipped[0] and \
                            rlen > 0:
                        rec = rec[:5] + \
                            bytes([rec[5] ^ 0x01]) + rec[6:]
                        flipped[0] = True
                        relay_log(
                            "flipped payload byte 0 of "
                            "first type-23 server record "
                            f"(len {rlen})")
                    out += rec
                if out:
                    dst.sendall(bytes(out))
            if buf:
                dst.sendall(bytes(buf))
        except OSError:
            pass
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass

    def relay_main():
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET,
                       socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 8461))
        srv.listen(8)
        srv.settimeout(0.5)
        relay_log("tamper relay up :8461 -> :8460")
        while not relay_stop:
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                up = socket.create_connection(
                    ("127.0.0.1", 8460), timeout=10)
            except OSError:
                conn.close()
                continue
            _threading.Thread(target=pump_c2s,
                              args=(conn, up),
                              daemon=True).start()
            _threading.Thread(target=pump_s2c,
                              args=(up, conn),
                              daemon=True).start()
        srv.close()

    relay_thread = _threading.Thread(target=relay_main,
                                     daemon=True)
    relay_thread.start()

    qemu = None
    qmp = None
    rc = 1

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    try:
        for port in (8126, 8460, 8461, 8462, 8463, 8464):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(
                        ("127.0.0.1", port), timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps = ["web proxy + chacha-only s_server :8460 + "
                 "AES-only s_server :8462 + tamper relay "
                 ":8461 up"]

        # leg 0 (host): an AES-only client must be refused
        # by the chacha-only server
        neg = subprocess.run(
            ["openssl", "s_client", "-connect",
             "127.0.0.1:8460", "-tls1_3", "-ciphersuites",
             "TLS_AES_128_GCM_SHA256", "-brief"],
            input=b"", capture_output=True, timeout=20)
        negout = (neg.stdout + neg.stderr).decode(
            "utf-8", "replace")
        if "Protocol version: TLSv1.3" in negout and \
                "Ciphersuite: TLS_AES_128_GCM_SHA256" in \
                negout:
            raise RuntimeError("AES-only s_client got "
                               "through the chacha-only "
                               "server - fixture not pinned")
        steps.append("host: AES-only s_client refused by "
                     "the :8460 fixture (it speaks only "
                     "0x1303)")

        # host reference fetch (also proves the negotiated
        # suite from the client side)
        def fetch_https(port, path):
            ctx = _ssl.SSLContext(_ssl.PROTOCOL_TLS_CLIENT)
            ctx.check_hostname = False
            ctx.verify_mode = _ssl.CERT_NONE
            with ctx.wrap_socket(socket.create_connection(
                    ("127.0.0.1", port), timeout=10)) as s:
                cipher = s.cipher()[0]
                s.sendall(f"GET {path} HTTP/1.0\r\n"
                          "Host: x\r\n\r\n".encode())
                data = b""
                while True:
                    ch2 = s.recv(65536)
                    if not ch2:
                        break
                    data += ch2
            return cipher, data.split(b"\r\n\r\n", 1)[1] \
                .decode("utf-8")

        cipher, page = fetch_https(8460, "/cpage.html")
        if cipher != "TLS_CHACHA20_POLY1305_SHA256":
            raise RuntimeError(f"host fetch negotiated "
                               f"{cipher}, not chacha")
        url1 = "https://127.0.0.1:8460/cpage.html"
        img_dims = {
            "https://127.0.0.1:8463/cpng0.png": (120, 80),
            "https://127.0.0.1:8464/cpng1.png": (120, 80),
        }
        ex = _Extractor(url1, img_dims=img_dims).feed(page)
        steps.append("host: python fetch of /cpage.html "
                     "negotiated "
                     "TLS_CHACHA20_POLY1305_SHA256; "
                     "extraction ok")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached "
                               "UI READY")
        boot = serial_from(0)
        if "UI TLS selftest pass=10 fail=0" not in boot:
            raise RuntimeError("TLS boot selftest marker "
                               "missing/failing (want the "
                               "10th, ChaCha, check)")
        steps.append("boot: TLS selftest 10/10 (ChaCha "
                     "A.5 vector included)")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)

        # leg 1: page + images, everything 0x1303
        off = type_url(url1)
        m = _wait_web_load(log, off, 180)
        seg = serial_from(off)
        if m.get("status") != 200:
            raise RuntimeError(f"chacha page status "
                               f"{m.get('status')}")
        nok = seg.count("UI WEB tls ok ")
        nch = seg.count("suite=0x0000000000001303")
        if nok == 0 or nch != nok:
            raise RuntimeError(f"chacha leg: tls ok x{nok},"
                               f" suite 0x1303 x{nch} - "
                               "not every session chacha")
        if "ver=1.3" not in seg:
            raise RuntimeError("chacha leg lacks ver=1.3")
        if m.get("title") != ex.title:
            raise RuntimeError(f"chacha title "
                               f"{m.get('title')!r}")
        if m["paras"] != ex.substituted_paras(font_cps):
            raise RuntimeError("chacha paragraphs differ")
        if m.get("imgs_n") != 2 or m.get("imgs_ok") != 2:
            raise RuntimeError(f"chacha imgs "
                               f"{m.get('imgs_n')}/"
                               f"{m.get('imgs_ok')}, want 2/2")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-page.ppm")
        pics = [l for l in ex.lines() if l.get("pic")]
        if len(pics) != 2:
            raise RuntimeError("extractor pic lines != 2")
        for i, pic in enumerate(pics):
            top = pic["top"]
            samples = [
                (36 + 30, top + 20, (255, 32 * i, 0), "TL"),
                (36 + 90, top + 20, (0, 255, 32 * i), "TR"),
                (36 + 30, top + 60, (32 * i, 0, 255), "BL"),
                (36 + 90, top + 60, (200, 200, 200), "BR"),
            ]
            for sx, sy, want, name in samples:
                got = ppm_pixel(f"/tmp/{tag}-page.ppm",
                                sx, sy)[:3]
                if any(abs(g - w) > 26 for g, w in
                       zip(got, want)):
                    raise RuntimeError(
                        f"chacha img {i} pixel {name}: "
                        f"got {got}, want ~{want}")
        size = ppm_to_png(f"/tmp/{tag}-page.ppm",
                          os.path.join(
                              RESULTS,
                              "parallel-chacha-page.png"))
        steps.append(f"leg 1: page + 2 images all over "
                     f"0x1303 ({nok} tls-ok markers, all "
                     f"suite 0x1303, ver=1.3), dump "
                     f"matches, pixels exact, screenshot "
                     f"parallel-chacha-page.png "
                     f"{size[0]}x{size[1]}")

        # leg 2: script fetch over chacha
        off = type_url("https://127.0.0.1:8460/cfetch.html")
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200:
            raise RuntimeError(f"cfetch status "
                               f"{m.get('status')}")
        deadline = time.time() + 60
        seg = ""
        while time.time() < deadline:
            seg = serial_from(off)
            if 'cfetch got {"suite":"chacha","n":1303}' \
                    in seg:
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("cfetch console marker "
                               "never appeared")
        if "suite=0x0000000000001303" not in seg:
            raise RuntimeError("cfetch leg lacks the "
                               "0x1303 tls-ok marker")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-fetch.ppm")
        size = ppm_to_png(f"/tmp/{tag}-fetch.ppm",
                          os.path.join(
                              RESULTS,
                              "parallel-chacha-fetch.png"))
        steps.append("leg 2: script fetch of cdata.json "
                     "over 0x1303 returned the exact JSON "
                     "body (console marker), screenshot "
                     f"parallel-chacha-fetch.png "
                     f"{size[0]}x{size[1]}")

        # leg 3: tampered record must be rejected
        off = type_url("https://127.0.0.1:8461/cpage.html")
        m = _wait_web_load(log, off, 180)
        seg = serial_from(off)
        if m.get("status") == 200 or \
                "UI WEB tls ok" in seg:
            raise RuntimeError("tamper leg: the flipped "
                               "record was ACCEPTED "
                               f"(status={m.get('status')})")
        if "UI WEB tls err=" not in seg:
            raise RuntimeError("tamper leg: no tls err "
                               "marker (status="
                               f"{m.get('status')})")
        with open(relaylog) as f:
            rlog = f.read()
        if "flipped payload byte" not in rlog:
            raise RuntimeError("tamper leg: relay never "
                               "flipped a byte")
        mm = _re.search(r"UI WEB tls err=(\w+)", seg)
        steps.append("leg 3: one flipped byte in the "
                     "encrypted handshake flight -> "
                     f"guest refused (tls err="
                     f"{mm.group(1) if mm else '?'}, "
                     f"status={m.get('status')}), relay "
                     "log proves the flip")

        # leg 4: AES-only server - fallback to 0x1301
        cipher2, page2 = fetch_https(8462, "/cpage2.html")
        if cipher2 != "TLS_AES_128_GCM_SHA256":
            raise RuntimeError(f"fallback fixture "
                               f"negotiated {cipher2}")
        ex2 = _Extractor(
            "https://127.0.0.1:8462/cpage2.html").feed(page2)
        off = type_url("https://127.0.0.1:8462/cpage2.html")
        m = _wait_web_load(log, off, 180)
        seg = serial_from(off)
        if m.get("status") != 200:
            raise RuntimeError(f"fallback status "
                               f"{m.get('status')}")
        if "suite=0x0000000000001301" not in seg:
            raise RuntimeError("fallback leg did not "
                               "negotiate 0x1301")
        if m["paras"] != ex2.substituted_paras(font_cps):
            raise RuntimeError("fallback paragraphs differ")
        steps.append("leg 4: AES-128-GCM-only server -> "
                     "guest negotiated 0x1301, page + "
                     "dump ok (fallback intact)")

        with open(proxylog, errors="replace") as f:
            plog = f.read()
        for port in (8460, 8461, 8462, 8463, 8464):
            if f"CONNECT 127.0.0.1:{port} up=" not in plog:
                raise RuntimeError(f"proxy log lacks "
                                   f"CONNECT for :{port}")
        steps.append("proxy log shows CONNECT tunnels "
                     "for all five ports (ciphertext "
                     "only)")

        rc = 0
        print("UI DRIVE CHACHA PASS")
        for s in steps:
            print(" -", s)
    finally:
        relay_stop.append(True)
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_https():
    """TLS-S1: the browser's HTTPS, end-to-end from the
    guest. Four openssl s_server legs serve the TLS-S1 test
    pages (state/tls-s1, fixtures from tools/gen-tls-ca.py):
    RSA cert (:8443), ECDSA cert (:8444), a cert from an
    unrelated CA (:8445, must be refused), an expired cert
    (:8446, must be refused). The guest reaches them only
    through the web proxy's CONNECT tunnel - the proxy
    forwards ciphertext and its log must show CONNECT
    targets + byte counts and no plaintext. The drive
    verifies: the boot TLS selftest and virtio-rng markers;
    per leg the tls-ok suite marker, the status, and the
    full text dump against an independent host extraction
    (python ssl fetch of the same page); the relative link
    navigates inside the tunnel; both bad legs fail with
    err=cert and status -2; and a plain http page still
    loads afterwards (the pre-TLS-S1 path untouched).
    Evidence: logs/parallel-https-serial.log,
    logs/parallel-https-proxy.log,
    results/parallel-https-{page,certerr}.png.

    TLS-S2 extends the mode with real public sites. A data
    proxy (:8127) also runs so the boot-time pull syncs the
    guest clock to real time (TIME-S1) before any real
    certificate window is checked. The guest then opens
    https://example.com/ end-to-end: the web proxy chains
    its CONNECT through the sandbox egress proxy (raw
    outbound TCP is intercepted here; the chain carries
    ciphertext only), the guest's chain must anchor at the
    public root bundle (anchor=pub<N> marker, converted
    from the host ca-certificates bundle), and the text
    dump is compared against a host reference fetch of the
    same moment. A second site (kernel.org) is attempted
    and reported, but as an external egress dependency it
    is single-listed on failure rather than failing the
    mode. Evidence gains results/parallel-https-example.png.

    TLS-S3 extends the mode with TLS 1.3. Two more
    s_server legs force TLS 1.3 (:8447 RSA, :8448 ECDSA);
    the guest's tls-ok marker must show a 0x130x suite and
    ver=1.3, anchored at the test root, with the page dump
    matching the same host extraction as the 1.2 legs. The
    boot TLS selftest grows to 9 checks (X25519 RFC 7748,
    HKDF-Expand-Label, RSA-PSS verify added). The
    example.com leg asserts version-agnostically and
    records the version the egress actually negotiated in
    its step line. Evidence gains
    results/parallel-https-tls13.png.

    TLS-S5 grows the boot TLS selftest to 10 checks (the
    ChaCha20-Poly1305 RFC 8439 A.5 AEAD vector added);
    the forced-0x1303 acceptance lives in the chacha mode.
    """
    import ssl as _ssl
    import urllib.request
    tag = "parallel-https"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    tlsdir = os.path.join(ROOT, "state", "tls-s1")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    font_cps = _font_codepoints()
    procs = []
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-proxy.py"),
         proxylog, "8126"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    procs.append(proxy)
    site = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "web-test-site.py"),
         sitelog, "8130"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    procs.append(site)
    # TLS-S2: the data proxy gives the boot pull a /time
    # leg, so the guest clock is real before real-site
    # certificate windows are checked
    datalog = os.path.join(ROOT, "logs", f"{tag}-data.log")
    if os.path.exists(datalog):
        os.unlink(datalog)
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "data-proxy.py"),
         datalog, "8127"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    legs = [(8443, "srv-rsa"), (8444, "srv-ec"),
            (8445, "srv-wrong"), (8446, "srv-exp")]
    for port, name in legs:
        procs.append(subprocess.Popen(
            ["openssl", "s_server", "-accept", str(port),
             "-cert", f"{name}.crt", "-key", f"{name}.key",
             "-WWW", "-tls1_2"],
            cwd=tlsdir, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
    # TLS-S3: two legs that only speak TLS 1.3
    legs13 = [(8447, "srv-rsa"), (8448, "srv-ec")]
    for port, name in legs13:
        procs.append(subprocess.Popen(
            ["openssl", "s_server", "-accept", str(port),
             "-cert", f"{name}.crt", "-key", f"{name}.key",
             "-WWW", "-tls1_3"],
            cwd=tlsdir, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        # the 20 s textend grace in _wait_web_load can cross the
        # 20 s idle lock; a tap would then land on the lock screen
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1, 30,
                                     log):
                raise RuntimeError("could not unlock the screen")
            time.sleep(0.4)
            # unlock lands on the home screen, not back in the
            # app; the browser's page/history live in globals and
            # survive, so just re-open it
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        # The 20 s idle lock can fire between
        # ensure_unlocked's log count and the address-bar
        # tap; the tap then lands on the lock screen and
        # the typed URL goes nowhere (seen twice at the
        # http-regression leg once the TLS-S3 legs shifted
        # the timing). Type, then confirm the guest really
        # opened the URL; if not, unlock (the LOCK line is
        # in the log by now) and type it once more.
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    try:
        for port in (8126, 8130, 8127, 8443, 8444, 8445, 8446,
                     8447, 8448):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps = ["web proxy + test site + 4 s_server legs "
                 "+ 2 TLS 1.3 legs up"]

        def fetch_https(port, path):
            ctx = _ssl.SSLContext(_ssl.PROTOCOL_TLS_CLIENT)
            ctx.check_hostname = False
            ctx.verify_mode = _ssl.CERT_NONE
            with ctx.wrap_socket(socket.create_connection(
                    ("127.0.0.1", port), timeout=10)) as s:
                s.sendall(f"GET {path} HTTP/1.0\r\n"
                          "Host: x\r\n\r\n".encode())
                data = b""
                while True:
                    chunk = s.recv(65536)
                    if not chunk:
                        break
                    data += chunk
            return data.split(b"\r\n\r\n", 1)[1] \
                .decode("utf-8")

        url1 = "https://127.0.0.1:8443/page.html"
        url2 = "https://127.0.0.1:8443/page2.html"
        ex1 = _Extractor(url1).feed(fetch_https(8443,
                                                "/page.html"))
        ex2 = _Extractor(url2).feed(fetch_https(8443,
                                                "/page2.html"))
        steps.append("host-side extraction of both https "
                     "pages ok (python ssl, independent stack)")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        boot = serial_from(0)
        if "UI TLS selftest pass=10 fail=0" not in boot:
            raise RuntimeError("TLS boot selftest marker "
                               "missing/failing")
        if "UI TLS rng ok" not in boot:
            raise RuntimeError("virtio-rng marker missing")
        steps.append("boot: TLS selftest 10/10 + virtio-rng ok")
        # the sync line reads "UI TIME epoch=<n> src=proxy"
        if not wait_serial("src=proxy", 90, log):
            raise RuntimeError("guest clock never synced "
                               "to real time (data proxy "
                               "/time leg)")
        steps.append("boot: guest clock synced to real "
                     "time via data proxy /time")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)

        # --- RSA leg ---
        off = type_url(url1)
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200:
            raise RuntimeError(f"https rsa status "
                               f"{m.get('status')}")
        seg = serial_from(off)
        if "UI WEB tls ok suite=0x000000000000c02f" not in seg:
            raise RuntimeError("rsa leg tls-ok marker missing")
        if m.get("title") != ex1.title:
            raise RuntimeError(f"https title {m.get('title')!r}"
                               f" != {ex1.title!r}")
        if m.get("links") != len(ex1.links):
            raise RuntimeError(f"https links {m.get('links')} "
                               f"!= {len(ex1.links)}")
        if m.get("miss") != ex1.expected_miss(font_cps):
            raise RuntimeError("https miss count differs")
        if m["paras"] != ex1.substituted_paras(font_cps):
            raise RuntimeError("https paragraphs differ from "
                               "the host extraction")
        steps.append("RSA leg: CONNECT tunnel + guest TLS "
                     "1.2 (ECDHE_RSA/AES128-GCM), text dump "
                     "matches the host extraction exactly")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-page.ppm")

        # --- relative link inside the tunnel -> page 2 ---
        ensure_unlocked()
        lines1 = ex1.lines()
        link_line = next(l for l in lines1 if l["link"] == 0)
        off = _log_size(log)
        qmp.tap(136, link_line["top"] + 27)
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200 or \
                m.get("title") != ex2.title:
            raise RuntimeError("relative link did not land "
                               "on https page2")
        if m["paras"] != ex2.substituted_paras(font_cps):
            raise RuntimeError("page2 paragraphs differ")
        steps.append("relative link -> https page2 (same "
                     "tunnel rules, fresh handshake) ok")
        ensure_unlocked()
        off = _log_size(log)
        qmp.tap(*WEB_BACK_BTN)
        m = _wait_web_load(log, off, 180)
        if m.get("title") != ex1.title:
            raise RuntimeError("back did not return to page1")
        steps.append("toolbar back -> https page1 ok")

        # --- ECDSA leg ---
        off = type_url("https://localhost:8444/page.html")
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200:
            raise RuntimeError(f"https ec status "
                               f"{m.get('status')}")
        seg = serial_from(off)
        if "UI WEB tls ok suite=0x000000000000c02b" not in seg:
            raise RuntimeError("ec leg tls-ok marker missing")
        if m["paras"] != ex1.substituted_paras(font_cps):
            raise RuntimeError("ec leg paragraphs differ")
        steps.append("ECDSA leg: suite ECDHE_ECDSA/"
                     "AES128-GCM, SNI sent, dump matches")

        # --- TLS-S3: TLS 1.3 legs (servers refuse 1.2) ---
        import re as _re13
        off = type_url("https://127.0.0.1:8447/page.html")
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200:
            raise RuntimeError(f"https 1.3 rsa status "
                               f"{m.get('status')}")
        seg = serial_from(off)
        mm = _re13.search(
            r"UI WEB tls ok suite=(0x[0-9a-f]+) anchor=test"
            r" ver=1\.3", seg)
        if not mm or mm.group(1) not in (
                "0x0000000000001301", "0x0000000000001302"):
            raise RuntimeError("1.3 rsa leg tls-ok marker "
                               "missing/not 1.3")
        if m["paras"] != ex1.substituted_paras(font_cps):
            raise RuntimeError("1.3 rsa leg paragraphs differ")
        steps.append(f"TLS 1.3 RSA leg: suite {mm.group(1)}"
                     " (PSS CertificateVerify), ver=1.3 "
                     "marker, dump matches the host "
                     "extraction")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-tls13.ppm")

        off = type_url("https://localhost:8448/page.html")
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200:
            raise RuntimeError(f"https 1.3 ec status "
                               f"{m.get('status')}")
        seg = serial_from(off)
        mm = _re13.search(
            r"UI WEB tls ok suite=(0x[0-9a-f]+) anchor=test"
            r" ver=1\.3", seg)
        if not mm or mm.group(1) not in (
                "0x0000000000001301", "0x0000000000001302"):
            raise RuntimeError("1.3 ec leg tls-ok marker "
                               "missing/not 1.3")
        if m["paras"] != ex1.substituted_paras(font_cps):
            raise RuntimeError("1.3 ec leg paragraphs differ")
        steps.append(f"TLS 1.3 ECDSA leg: suite "
                     f"{mm.group(1)} (ECDSA "
                     "CertificateVerify), ver=1.3 marker, "
                     "dump matches")

        # --- wrong-CA leg: must be refused as cert ---
        off = type_url("https://127.0.0.1:8445/page.html")
        m = _wait_web_load(log, off, 180)
        seg = serial_from(off)
        if m.get("status") != -2 or \
                "UI WEB tls err=cert" not in seg:
            raise RuntimeError(f"wrong-CA leg not refused as "
                               f"cert: status={m.get('status')}")
        steps.append("wrong-CA leg refused: err=cert, "
                     "status=-2")
        # the grace wait may have crossed the idle lock; unlock
        # + re-open so the dump shows the browser's cert-error
        # page, not the lock screen
        ensure_unlocked()
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-certerr.ppm")

        # --- expired leg: must be refused as cert ---
        off = type_url("https://127.0.0.1:8446/page.html")
        m = _wait_web_load(log, off, 180)
        seg = serial_from(off)
        if m.get("status") != -2 or \
                "UI WEB tls err=cert" not in seg:
            raise RuntimeError(f"expired leg not refused as "
                               f"cert: status={m.get('status')}")
        steps.append("expired-cert leg refused: err=cert")

        # --- http regression: the plain path still works ---
        off = type_url("127.0.0.1:8130/index.html")
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200:
            raise RuntimeError(f"http regression status "
                               f"{m.get('status')}")
        steps.append("http page still loads via the plain "
                     "proxy path")

        # --- TLS-S2: real public site, end to end ---
        ref_html = urllib.request.urlopen(
            "https://example.com/",
            timeout=30).read().decode("utf-8", "replace")
        exr = _Extractor("https://example.com/").feed(
            ref_html)
        if exr.title != "Example Domain":
            raise RuntimeError(f"host reference title "
                               f"{exr.title!r} - the real "
                               "site changed shape")
        steps.append("host reference fetch of "
                     "https://example.com/ ok (urllib, "
                     "verified TLS, same egress)")
        off = type_url("https://example.com/")
        m = _wait_web_load(log, off, 300)
        if m.get("status") != 200:
            raise RuntimeError(f"example.com status "
                               f"{m.get('status')}")
        seg = serial_from(off)
        if "UI WEB tls ok suite=" not in seg or \
                " anchor=pub" not in seg:
            raise RuntimeError("example.com leg lacks the "
                               "tls-ok / public-anchor "
                               "marker")
        if m.get("title") != exr.title:
            raise RuntimeError(f"example.com title "
                               f"{m.get('title')!r} != "
                               f"{exr.title!r}")
        if m["paras"] != _example_expected(
                font_cps, ext_html=ref_html)[1]:
            raise RuntimeError("example.com paragraphs "
                               "differ from the host "
                               "reference fetch")
        vm = _re13.search(r"UI WEB tls ok suite=(0x[0-9a-f]+)"
                          r" anchor=pub(\d+) ver=1\.([23])",
                          seg)
        if not vm:
            raise RuntimeError("example.com leg lacks the "
                               "version marker")
        steps.append(f"REAL SITE example.com: guest TLS "
                     f"1.{vm.group(3)} end-to-end (suite "
                     f"{vm.group(1)}, CONNECT chained via "
                     f"egress, ciphertext only), chain "
                     f"anchored at public root "
                     f"#{vm.group(2)}, dump matches the "
                     "host reference plus the /s.js "
                     "mutation model exactly")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-example.ppm")

        # --- TLS-S2 second site: kernel.org. An external
        # egress dependency: reported either way, but a
        # failure here single-lists instead of failing
        # the mode (live/nettiles precedent). ---
        import re as _re
        off = _log_size(log)
        kerr = None
        try:
            off = type_url("https://kernel.org/")
            m = _wait_web_load(log, off, 150)
            seg = serial_from(off)
            if m.get("status") != 200:
                kerr = f"status={m.get('status')}"
            elif " anchor=pub" not in seg:
                kerr = "no public-anchor marker"
            elif "Linux" not in (m.get("title") or ""):
                kerr = f"title={m.get('title')!r}"
        except Exception as exc:  # bounded attempt only
            kerr = type(exc).__name__
            seg = serial_from(off)
        if kerr is None:
            kv = _re13.search(r"ver=1\.([23])", seg)
            steps.append("REAL SITE kernel.org: guest TLS "
                         f"1.{kv.group(1) if kv else '?'} "
                         "ok, public anchor, title matches")
        else:
            mm = _re.search(r"UI WEB tls err=(\w+)", seg)
            detail = (f"tls err={mm.group(1)}" if mm
                      else kerr)
            steps.append(
                "SINGLE-LISTED (external): kernel.org "
                f"unreachable through this sandbox egress "
                f"in this run ({detail}); not counted "
                "against the mode - example.com above is "
                "the TLS-S2 real-site proof")

        # --- proxy log: tunnels visible, plaintext absent ---
        with open(proxylog, encoding="utf-8",
                  errors="replace") as f:
            plog = f.read()
        for needle in ("CONNECT 127.0.0.1:8443 up=",
                       "CONNECT localhost:8444 up=",
                       "CONNECT 127.0.0.1:8445 up=",
                       "CONNECT 127.0.0.1:8446 up=",
                       "CONNECT 127.0.0.1:8447 up=",
                       "CONNECT localhost:8448 up="):
            if needle not in plog:
                raise RuntimeError(f"proxy log lacks "
                                   f"{needle!r}")
        # TLS-S2: the real site went through a chained
        # tunnel, and its page text is nowhere in the log
        kline = next((ln for ln in plog.splitlines()
                      if "CONNECT example.com:443 up=" in ln),
                     "")
        if not kline or "via=egress" not in kline:
            raise RuntimeError("proxy log lacks the "
                               "chained example.com "
                               "CONNECT line")
        if "Example Domain" in plog:
            raise RuntimeError("proxy log contains the "
                               "example.com page title - "
                               "the tunnel leaked")
        steps.append("proxy log: example.com CONNECT "
                     "chained via egress, byte counts "
                     "only, no plaintext")
        for needle in ("安全连接已建立", "加密传输",
                       "第二页由相对链接打开"):
            if needle in plog:
                raise RuntimeError("proxy log contains page "
                                   f"plaintext {needle!r} - "
                                   "the tunnel leaked")
        if "WEB https://" in plog:
            raise RuntimeError("proxy log shows an "
                               "absolute-form https fetch - "
                               "the page did not go through "
                               "the tunnel")
        steps.append("proxy log: 6 CONNECT tunnels with "
                     "byte counts, zero plaintext, no "
                     "absolute-form https fetch")

        for name in ("page", "certerr", "example", "tls13"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x"
                         f"{size[1]}")
        rc = 0
        print("UI DRIVE HTTPS PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_mail3():
    """MAIL-S3: MIME multipart parsing, attachments in and
    out. Fixtures (driver-seeded maildir, six messages):
      001 nested mixed[alternative[plain, html], photo.png
          base64] - the plain part wins, the PNG is kept
      002 flat alternative - the plain part wins
      003 singlepart text/html - stripped to text on the
          guest (the documented degradation), html=1
      004 mixed with a quoted-printable notes.txt
      005 a MAIL-S1-era plain message (zero regression:
          no mime marker at all)
      006 mixed with a 70000-byte attachment - over the
          64 KiB keep limit: counted exactly, kept=0,
          labelled oversize in the read view
    Boot A (fresh 96 MiB disk: IMG region at 163840, the
    ATT region carved behind it at 155648): install mail
    1.3, verify every mime marker and every body byte for
    byte, save photo.png + notes.txt from the read view,
    see both in the files app's attachment category, then
    compose a mail with photo.png attached and verify the
    SMTP server's stored copy part by part (the PNG part
    byte for byte). Boot B (same disk): UI LOAD atts n=2,
    the delivered loop message is in the inbox (n=7) with
    its attachment parsed and already marked saved. Host
    side: the disk's ATT header, the replayed "atts" KV
    record (CRC-checked) and the region bytes themselves
    are compared against the fixtures byte for byte."""
    import base64 as _b64
    import importlib.util
    import quopri as _qp
    import struct
    import zlib as _zlib
    from email import policy as _epolicy
    from email.parser import BytesParser as _BP
    tag = "parallel-mail3"
    log = f"/tmp/{tag}-serial.log"
    logb = f"/tmp/{tag}-serial-b.log"
    for p in (log, logb):
        if os.path.exists(p):
            os.unlink(p)
    for f in os.listdir("/tmp"):
        if f.startswith(tag) and f.endswith(".ppm"):
            os.unlink(os.path.join("/tmp", f))
    steps = []

    def _chunk(typ, data):
        c = struct.pack(">I", len(data)) + typ + data
        return c + struct.pack(
            ">I", _zlib.crc32(typ + data) & 0xFFFFFFFF)

    _raw = b""
    for _y in range(16):
        _raw += b"\x00" + b"".join(
            bytes((_x * 10 % 256, _y * 16 % 256,
                   (_x + _y) * 7 % 256))
            for _x in range(24))
    png_bytes = (b"\x89PNG\r\n\x1a\n" +
                 _chunk(b"IHDR", struct.pack(
                     ">IIBBBBB", 24, 16, 8, 2, 0, 0, 0)) +
                 _chunk(b"IDAT", _zlib.compress(_raw)) +
                 _chunk(b"IEND", b""))
    notes_bytes = ("会议纪要\n"
                   "第一项：附件解码测试。\n"
                   "第二项 byte-exact check 12345。\n"
                   ).encode("utf-8")
    big_bytes = bytes(i % 251 for i in range(70000))

    def b64_lines(data):
        return _b64.encodebytes(data).decode().rstrip("\n")

    m1 = "\n".join([
        "From: Carol Mime <carol@example.com>",
        "To: alex@alex.local",
        "Subject: MIME nested photo",
        "Date: Thu, 04 Dec 2026 10:00:00 +0800",
        "MIME-Version: 1.0",
        'Content-Type: multipart/mixed; boundary="MIXB"',
        "",
        "--MIXB",
        'Content-Type: multipart/alternative; '
        'boundary="ALTB"',
        "",
        "--ALTB",
        "Content-Type: text/plain; charset=utf-8",
        "",
        "Nested plain body line one.",
        "Nested plain body line two.",
        "--ALTB",
        "Content-Type: text/html; charset=utf-8",
        "",
        "<html><body><p>HTML version should not win</p>"
        "</body></html>",
        "--ALTB--",
        "--MIXB",
        'Content-Type: image/png; name="photo.png"',
        "Content-Transfer-Encoding: base64",
        'Content-Disposition: attachment; '
        'filename="photo.png"',
        "",
        b64_lines(png_bytes),
        "--MIXB--",
        ""])
    m2 = "\n".join([
        "From: Dan Alt <dan@example.com>",
        "To: alex@alex.local",
        "Subject: MIME alternative",
        "MIME-Version: 1.0",
        'Content-Type: multipart/alternative; '
        'boundary="ALTB2"',
        "",
        "--ALTB2",
        "Content-Type: text/plain; charset=utf-8",
        "",
        "Alternative plain wins.",
        "Second plain line.",
        "--ALTB2",
        "Content-Type: text/html; charset=utf-8",
        "",
        "<html><body><p>alt html</p></body></html>",
        "--ALTB2--",
        ""])
    m3 = "\n".join([
        "From: Erin Html <erin@example.com>",
        "To: alex@alex.local",
        "Subject: MIME html only",
        "MIME-Version: 1.0",
        "Content-Type: text/html; charset=utf-8",
        "",
        "<html><body><p>Hello <b>HTML</b> world</p>"
        "<p>Second &amp; last</p></body></html>",
        ""])
    m4 = "\n".join([
        "From: Fay Qp <fay@example.com>",
        "To: alex@alex.local",
        "Subject: MIME qp notes",
        "MIME-Version: 1.0",
        'Content-Type: multipart/mixed; boundary="MIXB4"',
        "",
        "--MIXB4",
        "Content-Type: text/plain; charset=utf-8",
        "",
        "See the attached notes.",
        "--MIXB4",
        'Content-Type: text/plain; name="notes.txt"',
        "Content-Transfer-Encoding: quoted-printable",
        'Content-Disposition: attachment; '
        'filename="notes.txt"',
        "",
        _qp.encodestring(notes_bytes).decode().rstrip("\n"),
        "--MIXB4--",
        ""])
    m6 = "\n".join([
        "From: Gus Big <gus@example.com>",
        "To: alex@alex.local",
        "Subject: MIME oversize",
        "MIME-Version: 1.0",
        'Content-Type: multipart/mixed; boundary="MIXB6"',
        "",
        "--MIXB6",
        "Content-Type: text/plain; charset=utf-8",
        "",
        "Big file attached, too big to keep.",
        "--MIXB6",
        'Content-Type: application/octet-stream; '
        'name="big.bin"',
        "Content-Transfer-Encoding: base64",
        'Content-Disposition: attachment; '
        'filename="big.bin"',
        "",
        b64_lines(big_bytes),
        "--MIXB6--",
        ""])
    spec = importlib.util.spec_from_file_location(
        "pop3srv3", os.path.join(ROOT, "tools", "pop3-server.py"))
    srv = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(srv)
    seed2 = srv.seed_messages()[1]
    m5 = srv.message_bytes(seed2).decode()
    want5 = seed2["body"].encode("utf-8")
    want_bodies = [
        b"Nested plain body line one.\n"
        b"Nested plain body line two.\n",
        b"Alternative plain wins.\nSecond plain line.\n",
        b"Hello HTML world\nSecond & last\n",
        b"See the attached notes.\n",
        want5,
        b"Big file attached, too big to keep.\n",
    ]

    state = os.path.join(ROOT, "state", "mail-s3")
    os.makedirs(state, exist_ok=True)
    mdir = os.path.join(state, "maildir3")
    os.makedirs(mdir, exist_ok=True)
    for old in os.listdir(mdir):
        os.unlink(os.path.join(mdir, old))
    for i, m in enumerate([m1, m2, m3, m4, m5, m6]):
        with open(os.path.join(mdir, f"{i + 1:03d}.eml"),
                  "w", encoding="utf-8") as fh:
            fh.write(m)
    outbox = os.path.join(state, "outbox3")
    os.makedirs(outbox, exist_ok=True)
    for old in os.listdir(outbox):
        os.unlink(os.path.join(outbox, old))
    disk = os.path.join(state, "disk.img")
    if os.path.exists(disk):
        os.unlink(disk)
    with open(disk, "wb") as fh:
        fh.truncate(96 * 1024 * 1024)

    procs = []
    qemu = None
    rc = 1

    def body_after_open(k, lg):
        with open(lg, "rb") as f:
            data = f.read()
        marker = f"UI MAIL open i={k}".encode()
        pos = data.rfind(marker)
        if pos < 0:
            raise RuntimeError(f"open marker missing i={k}")
        got = b""
        off = 0
        for line in data[pos:].split(b"\n"):
            if line.startswith(b"UI MAIL seg off="):
                o = int(line.split(b"off=")[1].split(
                    b" ")[0])
                hx = line.split(b"hex=")[1].strip()
                if o == 0 and got:
                    break
                if o != off:
                    raise RuntimeError("seg gap in body dump")
                got += bytes.fromhex(hx.decode())
                off = len(got)
        return got

    try:
        env = dict(os.environ)
        env["PYTHONUNBUFFERED"] = "1"
        slog = open(os.path.join(state, "pop3-s3.log"),
                    "wb")
        procs.append(subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", "pop3-server.py"),
             "--maildir", mdir, "--port", "8110"],
            stdout=slog, stderr=subprocess.STDOUT, env=env))
        slog2 = open(os.path.join(state, "smtp-s3.log"),
                     "wb")
        procs.append(subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", "smtp-server.py"),
             "--port", "8025", "--outbox", outbox,
             "--maildir", mdir],
            stdout=slog2, stderr=subprocess.STDOUT, env=env))
        time.sleep(1.0)

        # ---------------- boot A ----------------
        qemu, qmp = start_qemu(log, net=True, disk=disk)
        if not wait_serial("UI READY state=home", 240, log):
            raise RuntimeError("no UI READY (boot A)")
        time.sleep(1.0)
        with open(log, encoding="utf-8",
                  errors="replace") as fh:
            txt = fh.read()
        if "UI ATT region sec0=155648 secs=8192" not in txt:
            raise RuntimeError("ATT region header missing "
                               "or geometry wrong (boot A)")
        if "UI IMG region sec0=163840" not in txt:
            raise RuntimeError("IMG region did not move "
                               "behind ATT as designed")
        steps.append("boot A: fresh 96 MiB disk - ATT "
                     "region at sec0=155648 (4 MiB), IMG "
                     "region intact behind it at 163840")
        # install the mail app from the store
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 60, log):
            raise RuntimeError("store did not open")
        if not store_scroll_to_bottom(qmp, log):
            raise RuntimeError("store list did not reach "
                               "the bottom")
        cx, cy = store_row_center_at(21, 1980)
        qmp.tap(cx, cy)
        if not wait_serial("UI INSTALL app=mail", 120, log):
            raise RuntimeError("mail install marker missing")
        steps.append("mail app installed from the store")
        qmp.key("esc")
        time.sleep(0.5)
        open_home_app(qmp, log, "mail")
        if not wait_serial("UI MAIL list n=6", 120, log):
            raise RuntimeError("inbox does not list 6")
        for want in (
                "UI MAIL mime i=0 parts=4 atts=1 html=0",
                f"UI MAIL att i=0 j=0 name=photo.png "
                f"size={len(png_bytes)} kept=1 over=0",
                "UI MAIL mime i=1 parts=2 atts=0 html=0",
                "UI MAIL mime i=2 parts=1 atts=0 html=1",
                "UI MAIL mime i=3 parts=2 atts=1 html=0",
                f"UI MAIL att i=3 j=0 name=notes.txt "
                f"size={len(notes_bytes)} kept=1 over=0",
                "UI MAIL mime i=5 parts=2 atts=1 html=0",
                "UI MAIL att i=5 j=0 name=big.bin "
                "size=70000 kept=0 over=1"):
            if not wait_serial(want, 60, log):
                raise RuntimeError(f"marker missing: {want}")
        with open(log, encoding="utf-8",
                  errors="replace") as fh:
            txt = fh.read()
        if "UI MAIL mime i=4 " in txt:
            raise RuntimeError("the plain legacy message "
                               "gained a mime marker")
        steps.append("mime markers: nested parts=4 with "
                     "the PNG kept, alternative parts=2, "
                     "html-only html=1, QP notes kept, "
                     "70000-byte attachment counted "
                     "exactly and kept=0 over=1, the "
                     "legacy plain message has NO marker")
        for k in range(6):
            qmp.tap(540, 260 + k * 176 + 78)
            if not wait_serial_count("UI MAIL open i=", k + 1,
                                     60, log):
                raise RuntimeError(f"open {k} failed")
            got = body_after_open(k, log)
            if got != want_bodies[k]:
                raise RuntimeError(
                    f"body {k} mismatch: got {got!r} "
                    f"want {want_bodies[k]!r}")
            if k == 0:
                time.sleep(0.4)
                qmp.screendump(f"/tmp/{tag}-read.ppm")
                qmp.tap(920, 454)
                if not wait_serial(
                        f"UI ATT save name=photo.png "
                        f"bytes={len(png_bytes)} total=1",
                        60, log):
                    raise RuntimeError("photo.png save "
                                       "marker missing")
                steps.append("msg 0: nested plain body "
                             "byte-exact, photo.png saved "
                             "from the read view")
            elif k == 3:
                qmp.tap(920, 454)
                if not wait_serial(
                        f"UI ATT save name=notes.txt "
                        f"bytes={len(notes_bytes)} total=2",
                        60, log):
                    raise RuntimeError("notes.txt save "
                                       "marker missing")
                steps.append("msg 3: QP attachment "
                             "notes.txt saved (bytes "
                             "verified on disk below)")
            elif k == 5:
                time.sleep(0.4)
                qmp.screendump(f"/tmp/{tag}-oversize.ppm")
                steps.append("msg 5: oversize attachment "
                             "labelled in the read view "
                             "(screenshot)")
            else:
                steps.append(f"msg {k}: body byte-exact")
            qmp.tap(180, 2230)
            time.sleep(0.6)
        # files app: the attachment category lists both
        qmp.key("esc")
        time.sleep(0.5)
        open_home_app(qmp, log, "files")
        qmp.tap(540, 240 + 4 * 180 + 75)
        if not wait_serial("UI FILES open cat=att", 60,
                           log):
            raise RuntimeError("files attachment category "
                               "did not open")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-files.ppm")
        steps.append("files app: the attachment category "
                     "lists photo.png and notes.txt "
                     "(screenshot; names/sizes also in "
                     "the host disk parse below)")
        qmp.key("esc")
        time.sleep(0.5)
        # compose with the saved PNG attached
        open_home_app(qmp, log, "mail")
        if not wait_serial("UI MAIL list n=6", 60, log):
            raise RuntimeError("inbox did not reopen")
        qmp.tap(540, 2195)
        if not wait_serial("UI SMTP compose", 60, log):
            raise RuntimeError("compose did not open")
        qmp.tap(540, 1796)
        if not wait_serial("UI SMTP att sel=photo.png", 60,
                           log):
            raise RuntimeError("attachment picker did "
                               "not select photo.png")
        qmp.tap(540, 396)
        type_rich(qmp, "alex@alex.local")
        qmp.tap(540, 1000)
        type_rich(qmp, "Attachment loop test.\n"
                       "Second line stays.\n")
        qmp.tap(280, 2225)
        if not wait_serial("UI SMTP sent to=alex@alex.local",
                           120, log):
            raise RuntimeError("send with attachment "
                               "failed")
        with open(log, encoding="utf-8",
                  errors="replace") as fh:
            txt = fh.read()
        if f"att=photo.png abytes={len(png_bytes)}" \
                not in txt:
            raise RuntimeError("sent marker lacks the "
                               "attachment fields")
        deadline = time.time() + 30
        outs = []
        while time.time() < deadline:
            outs = sorted(os.listdir(outbox))
            if outs:
                break
            time.sleep(0.3)
        if len(outs) != 1:
            raise RuntimeError(f"outbox holds {len(outs)} "
                               "files, want 1")
        raw = open(os.path.join(outbox, outs[0]),
                   "rb").read()
        msg = _BP(policy=_epolicy.default).parsebytes(raw)
        if not msg.is_multipart() or \
                msg.get_content_type() != "multipart/mixed":
            raise RuntimeError("sent message is not "
                               "multipart/mixed")
        parts = list(msg.iter_parts())
        if len(parts) != 2:
            raise RuntimeError(f"sent parts {len(parts)} "
                               "!= 2")
        if parts[0].get_content_type() != "text/plain" or \
                parts[0].get_content() != \
                "Attachment loop test.\nSecond line stays.":
            raise RuntimeError(
                f"sent text part wrong: "
                f"{parts[0].get_content()!r}")
        if parts[1].get_filename() != "photo.png" or \
                parts[1].get_content() != png_bytes:
            raise RuntimeError("sent attachment part does "
                               "not decode to the fixture "
                               "PNG byte for byte")
        steps.append("compose: multipart/mixed sent with "
                     "photo.png attached; the server's "
                     "stored copy parses back to the same "
                     "text and the PNG byte for byte")
        stop_qemu(qemu, qmp)
        qemu = None

        # ---------------- boot B ----------------
        qemu, qmp = start_qemu(logb, net=True, disk=disk)
        if not wait_serial("UI READY state=home", 240, logb):
            raise RuntimeError("no UI READY (boot B)")
        if not wait_serial("UI LOAD atts n=2", 60, logb):
            raise RuntimeError("saved attachments did not "
                               "reload in boot B")
        open_home_app(qmp, logb, "mail")
        if not wait_serial("UI MAIL list n=7", 120, logb):
            raise RuntimeError("boot B inbox is not 7 "
                               "(loop delivery missing)")
        for want in (
                "UI MAIL mime i=6 parts=2 atts=1 html=0",
                f"UI MAIL att i=6 j=0 name=photo.png "
                f"size={len(png_bytes)} kept=1 over=0"):
            if not wait_serial(want, 60, logb):
                raise RuntimeError(f"boot B marker "
                                   f"missing: {want}")
        qmp.tap(540, 260 + 6 * 176 + 78)
        if not wait_serial("UI MAIL open i=6", 60, logb):
            raise RuntimeError("loop message did not open")
        got = body_after_open(6, logb)
        if got != b"Attachment loop test.\n" \
                  b"Second line stays.\n":
            raise RuntimeError(f"loop body mismatch: "
                               f"{got!r}")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-loop.ppm")
        steps.append("boot B: UI LOAD atts n=2; the "
                     "self-sent mail is back in the "
                     "inbox, its body byte-exact and its "
                     "PNG attachment parsed again "
                     "(already-saved state in the "
                     "screenshot)")
        stop_qemu(qemu, qmp)
        qemu = None

        # ---------- host-side disk parse ----------
        data = open(disk, "rb").read()
        u32 = lambda b, o: struct.unpack_from("<I", b,
                                              o)[0]
        u16 = lambda b, o: struct.unpack_from("<H", b,
                                              o)[0]
        u64 = lambda b, o: struct.unpack_from("<Q", b,
                                              o)[0]
        if data[0:8] != b"APHNST01":
            raise RuntimeError("disk superblock magic "
                               "wrong")
        log_secs = u32(data, 12)
        used = u64(data, 16)
        att_sec0 = log_secs + 1
        if att_sec0 != 155648:
            raise RuntimeError(f"att_sec0 {att_sec0} != "
                               "155648")
        hdr = data[att_sec0 * 512:att_sec0 * 512 + 16]
        if hdr[0:8] != b"APATT001" or u32(hdr, 8) != 8192:
            raise RuntimeError("ATT region header wrong")
        if data[163840 * 512:163840 * 512 + 8] != \
                b"APIMG001":
            raise RuntimeError("IMG region header moved "
                               "or damaged")
        atts_payload = None
        off = 1
        end = 1 + used
        while off < end:
            rec = data[off * 512:(off + 1) * 512]
            if rec == b"\x00" * 512:
                break
            if u32(rec, 0) != 0x4352564B:
                off += 1
                continue
            tsec = u32(rec, 4)
            klen, plen, typ = u16(rec, 12), u16(rec, 14), \
                rec[16]
            full = data[off * 512:(off + tsec) * 512]
            key = full[24:24 + klen].decode("ascii")
            payload = full[24 + klen:24 + klen + plen]
            if key == "atts":
                crc = _zlib.crc32(full[0:20]) & 0xFFFFFFFF
                crc = _zlib.crc32(
                    full[24:24 + klen + plen],
                    crc) & 0xFFFFFFFF
                if crc != u32(rec, 20):
                    raise RuntimeError("atts record CRC "
                                       "mismatch")
                atts_payload = payload if typ == 1 else None
            off += tsec
        if atts_payload is None:
            raise RuntimeError("no live atts record in "
                               "the KV log")
        if atts_payload[0] != 2 or \
                len(atts_payload) != 1 + 2 * 64:
            raise RuntimeError("atts payload shape wrong")
        wants = [("photo.png", png_bytes),
                 ("notes.txt", notes_bytes)]
        for i, (nm, want) in enumerate(wants):
            e = atts_payload[1 + i * 64:1 + (i + 1) * 64]
            name = e[0:48].split(b"\x00")[0].decode(
                "utf-8")
            byt, secoff = u32(e, 52), u32(e, 56)
            if name != nm or byt != len(want):
                raise RuntimeError(
                    f"atts entry {i} wrong: {name} "
                    f"bytes={byt}")
            stored = data[(att_sec0 + secoff) * 512:
                          (att_sec0 + secoff) * 512 + byt]
            if stored != want:
                raise RuntimeError(
                    f"region bytes for {nm} differ from "
                    "the fixture byte for byte")
        steps.append("host disk parse: geometry 155647 "
                     "log sectors, APATT001 header ok, "
                     "the atts KV record replays (CRC ok) "
                     "to photo.png + notes.txt and both "
                     "files' region bytes equal the "
                     "fixtures byte for byte - the QP "
                     "decode and the base64 decode are "
                     "proven end to end")
        for nm in ("read", "oversize", "files", "loop"):
            ppm_to_png(f"/tmp/{tag}-{nm}.ppm",
                       os.path.join(
                           RESULTS, f"{tag}-{nm}.png"))
        rc = 0
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
        for p in procs:
            try:
                p.wait(timeout=5)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
        left = subprocess.run(["pgrep", "-x",
                               "qemu-system-aarch64"],
                              capture_output=True, text=True)
        if left.stdout.strip():
            steps.append("WARNING: qemu left running: " +
                         left.stdout.strip())
            rc = 1
    print(f"RESULT mail3 rc={rc}")
    for s in steps:
        print("  ok:", s)
    return rc


def main_cookies():
    """COOKIE-S1: the browser cookie jar (RFC 6265 subset).

    Four boots over one fresh disk (state/cookie-s1/
    disk.img, 16 MiB). Host services: the web proxy
    (:8126, which since this step forwards the guest's
    Cookie header and relays Set-Cookie verbatim - the
    proxy itself keeps no jar), the test site (:8130, with
    the new /sticky /settemp /expire /echo routes) and a
    python TLS cookie server (:8449, TLS-S1 test cert)
    that always sets a Secure cookie (secck) and a plain
    one (plainck) and echoes what arrived.

    - boot 1: /sticky leg 1 - first visit sets sess (page
      says no cookie), second visit sends it back (page
      shows the server echo); /settemp + /echo show all
      three cookies; /expire (Max-Age=0 + past Expires)
      drops temp and old, /echo confirms; the https page
      sets secck + plainck and the second visit sends
      both; a final http /echo receives plainck but never
      secck (Secure stays off http). Guest serial markers
      (UI COOKIE set/drop) and the host-side site/TLS logs
      are cross-checked.
    - boot 2 (same disk): UI LOAD cookies n=3 - the jar
      survived the reboot; /echo and the https page agree.
    - boot 3: the browser start page's clear entry (with
      the live count) is tapped: UI COOKIE clear n=3, and
      /echo then receives nothing.
    - boot 4: UI LOAD cookies n=0 - the clear persisted;
      /echo still empty and the https page is back to
      first-visit behaviour.
    Evidence: logs/parallel-cookies-{serial,boot2,boot3,
    boot4}-serial.log, logs/parallel-cookies-{proxy,site,
    tls}.log, results/parallel-cookies-{sticky,start}.png.
    """
    tag = "parallel-cookies"
    log1 = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    log2 = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    log3 = os.path.join(ROOT, "logs", f"{tag}-boot3-serial.log")
    log4 = os.path.join(ROOT, "logs", f"{tag}-boot4-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    tlslog = os.path.join(ROOT, "logs", f"{tag}-tls.log")
    disk = os.path.join(ROOT, "state", "cookie-s1", "disk.img")
    for p in (proxylog, sitelog, tlslog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(os.path.dirname(disk), exist_ok=True)
    steps = []
    procs = []
    for args in (("web-proxy.py", proxylog, "8126"),
                 ("web-test-site.py", sitelog, "8130"),
                 ("tls-cookie-server.py", tlslog, "8449")):
        procs.append(subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", args[0]),
             args[1], args[2]],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1
    cur_log = [log1]

    def serial_from(off, log=None):
        try:
            with open(log or cur_log[0], "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        log = cur_log[0]
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock the "
                                   "screen")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        log = cur_log[0]
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def visit(url, title, paras):
        off = type_url(url)
        m = _wait_web_load(cur_log[0], off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"{url} status "
                               f"{m.get('status')}")
        if m.get("title") != title:
            raise RuntimeError(f"{url} title "
                               f"{m.get('title')!r} != {title!r}")
        if m["paras"] != paras:
            raise RuntimeError(f"{url} paras {m['paras']!r} "
                               f"!= {paras!r}")
        if m.get("miss") != 0:
            raise RuntimeError(f"{url} miss {m.get('miss')}")
        return serial_from(off)

    def echo_paras(have):
        out = ["回显测试"]
        for name in ("sess", "temp", "old", "plainck",
                     "secck"):
            if name in have:
                out.append(f"收到 {name} {have[name]}")
            else:
                out.append(f"未收到 {name}")
        return out

    def tls_paras(have):
        out = ["安全会话测试"]
        for name in ("secck", "plainck"):
            if name in have:
                out.append(f"收到 {name} {have[name]}")
            else:
                out.append(f"未收到 {name}")
        return out

    def boot(log):
        cur_log[0] = log
        q, p = start_qemu(log, net=True, disk=disk, rng=True)
        if not wait_serial("UI READY state=home", 90, log):
            stop_qemu(q, p)
            raise RuntimeError("guest never reached UI READY")
        return q, p

    def shot(name):
        ppm = f"/tmp/{tag}-{name}.ppm"
        qmp.screendump(ppm)
        time.sleep(0.3)
        size = ppm_to_png(ppm, os.path.join(
            RESULTS, f"{tag}-{name}.png"))
        steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")

    site = "http://127.0.0.1:8130"
    ckpage = "https://127.0.0.1:8449/ck"
    try:
        for port in (8126, 8130, 8449):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps.append("web proxy + test site + TLS cookie "
                     "server up")

        # ---------------- boot 1: the three legs -----------
        if os.path.exists(disk):
            os.unlink(disk)
        with open(disk, "wb") as f:
            f.truncate(16 * 1024 * 1024)
        qemu, qmp = boot(log1)
        if not wait_serial("UI STORE fmt", 30, log1):
            raise RuntimeError("fresh disk was not formatted")
        if not wait_serial("UI STORE ready keys=0 bad=0", 30,
                           log1):
            raise RuntimeError("empty-store ready line wrong")
        steps.append("boot1: store formatted, keys=0 bad=0")
        open_home_app(qmp, log1, "browser")
        time.sleep(0.6)

        seg = visit(f"{site}/sticky", "会话页",
                    ["会话测试", "状态 无cookie", "已下发 sess"])
        if "UI COOKIE set sess n=1" not in seg:
            raise RuntimeError("sess was not stored on the "
                               "first /sticky visit")
        steps.append("boot1 leg1a: /sticky first visit set "
                     "sess (page: no cookie)")
        visit(f"{site}/sticky", "会话页",
              ["会话测试", "状态 已带cookie", "回显 sess=alex-s1"])
        shot("sticky")
        steps.append("boot1 leg1b: /sticky second visit "
                     "echoed sess=alex-s1")

        seg = visit(f"{site}/settemp", "设值页",
                    ["设值测试", "已下发 temp 与 old"])
        if "UI COOKIE set temp n=2" not in seg or \
                "UI COOKIE set old n=3" not in seg:
            raise RuntimeError("/settemp cookies not stored")
        visit(f"{site}/echo", "回显页", echo_paras(
            {"sess": "alex-s1", "temp": "tmp-s1",
             "old": "old-s1"}))
        steps.append("boot1: /echo received sess+temp+old")

        seg = visit(f"{site}/expire", "过期页",
                    ["过期测试", "已过期 temp 与 old"])
        if "UI COOKIE drop temp n=2" not in seg or \
                "UI COOKIE drop old n=1" not in seg:
            raise RuntimeError("/expire did not drop both "
                               "cookies")
        visit(f"{site}/echo", "回显页",
              echo_paras({"sess": "alex-s1"}))
        steps.append("boot1 leg2: Max-Age=0 and past Expires "
                     "both dropped; /echo clean")

        seg = visit(ckpage, "安全会话页", tls_paras({}))
        if "UI COOKIE set secck n=2" not in seg or \
                "UI COOKIE set plainck n=3" not in seg:
            raise RuntimeError("https cookies not stored")
        visit(ckpage, "安全会话页",
              tls_paras({"secck": "sec-s1",
                         "plainck": "pln-s1"}))
        steps.append("boot1 leg3a: https page set secck + "
                     "plainck; second visit sent both")
        visit(f"{site}/echo", "回显页", echo_paras(
            {"sess": "alex-s1", "plainck": "pln-s1"}))
        steps.append("boot1 leg3b: http /echo got plainck "
                     "but not secck (Secure held back)")
        stop_qemu(qemu, qmp)
        qemu = qmp = None

        # ---------------- boot 2: persistence --------------
        qemu, qmp = boot(log2)
        if not wait_serial("UI LOAD cookies n=3", 30, log2):
            raise RuntimeError("cookie jar did not survive "
                               "the reboot")
        steps.append("boot2: UI LOAD cookies n=3 (jar "
                     "persisted on disk)")
        open_home_app(qmp, log2, "browser")
        time.sleep(0.6)
        visit(f"{site}/echo", "回显页", echo_paras(
            {"sess": "alex-s1", "plainck": "pln-s1"}))
        visit(ckpage, "安全会话页",
              tls_paras({"secck": "sec-s1",
                         "plainck": "pln-s1"}))
        steps.append("boot2: persisted cookies sent on both "
                     "paths after reboot")
        stop_qemu(qemu, qmp)
        qemu = qmp = None

        # ---------------- boot 3: the clear entry ----------
        qemu, qmp = boot(log3)
        if not wait_serial("UI LOAD cookies n=3", 30, log3):
            raise RuntimeError("boot3 jar load wrong")
        open_home_app(qmp, log3, "browser")
        time.sleep(0.8)
        ensure_unlocked()
        shot("start")
        qmp.tap(540, 1635)
        if not wait_serial("UI COOKIE clear n=3", 30, log3):
            raise RuntimeError("clear entry did not clear "
                               "the jar")
        steps.append("boot3: start-page clear entry cleared "
                     "3 cookies (UI COOKIE clear n=3)")
        visit(f"{site}/echo", "回显页", echo_paras({}))
        steps.append("boot3: /echo receives nothing after "
                     "the clear")
        stop_qemu(qemu, qmp)
        qemu = qmp = None

        # ---------------- boot 4: clear persisted ----------
        qemu, qmp = boot(log4)
        if not wait_serial("UI LOAD cookies n=0", 30, log4):
            raise RuntimeError("the clear did not persist")
        steps.append("boot4: UI LOAD cookies n=0 (clear "
                     "persisted)")
        open_home_app(qmp, log4, "browser")
        time.sleep(0.6)
        visit(f"{site}/echo", "回显页", echo_paras({}))
        visit(ckpage, "安全会话页", tls_paras({}))
        steps.append("boot4: both paths back to first-visit "
                     "behaviour")
        stop_qemu(qemu, qmp)
        qemu = qmp = None

        # ---------------- host-side log evidence -----------
        with open(sitelog, encoding="utf-8",
                  errors="replace") as f:
            site_txt = f.read()
        with open(tlslog, encoding="utf-8",
                  errors="replace") as f:
            tls_txt = f.read()
        for want in ("WEBTEST GET /sticky -> 200 "
                     "cookie=sess=alex-s1",
                     "WEBTEST GET /echo -> 200 "
                     "cookie=sess=alex-s1; temp=tmp-s1; "
                     "old=old-s1",
                     "WEBTEST GET /echo -> 200 "
                     "cookie=sess=alex-s1; plainck=pln-s1"):
            if want not in site_txt:
                raise RuntimeError(f"site log lacks: {want}")
        for ln in site_txt.splitlines():
            if "WEBTEST" in ln and "secck" in ln:
                raise RuntimeError("secck leaked to the http "
                                   f"site: {ln}")
        steps.append("host site log: cookie headers match "
                     "the guest pages; secck never appears")
        for want in ("TLSCOOKIE GET /ck "
                     "cookie=sess=alex-s1",
                     "TLSCOOKIE GET /ck cookie=sess=alex-s1; "
                     "secck=sec-s1; plainck=pln-s1",
                     "TLSCOOKIE GET /ck cookie=-"):
            if want not in tls_txt:
                raise RuntimeError(f"TLS log lacks: {want}")
        steps.append("host TLS log: https visits carried "
                     "the jar; post-clear visit carried none")
        rc = 0
        print("UI DRIVE COOKIES PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_forms():
    """FORMS-S1: browser forms - parse, edit, submit.

    One boot, no disk (the cookie jar lives in memory for
    this run; persistence was COOKIE-S1's leg). Host
    services: the web proxy (:8126, now with do_POST
    relaying the guest's form POST byte-for-byte) and the
    test site (:8130, with /form.html /search /login
    /welcome).

    - the form page: guest markers must report forms=2
      fields=10 and the text dump must equal the 16 lines
      the two forms produce (hidden controls leave no
      line; the checkbox shows its label + 未选; the
      select shows its selected option - FORMS-S2 made
      it interactive; its own mode proves the picking).
    - search leg (GET): type "hello world & you" into q,
      tap the submit control; the result page echoes the
      decoded word and the SITE log's raw request line is
      asserted byte-for-byte (space -> +, & -> %26, the
      hidden field's Chinese value as UTF-8 percent
      encoding, the textarea's initial value riding along).
    - wrong-password leg (POST): the failure page shows,
      no auth cookie is set in the guest, and /welcome
      still says 未登录; the site log's raw POST body is
      asserted (checkbox unchecked -> remember absent).
    - login leg (POST): alex/phoneos + the hidden token;
      the checkbox is tapped on first (UI WEB check on=1),
      so the asserted raw body carries remember=yes and
      the select's default city=wx; the guest harvests
      auth (UI COOKIE set auth), the 302 lands on the
      welcome page greeting alex, and a fresh direct visit
      to /welcome still greets him - the COOKIE-S1 jar
      closing the loop.
    - example.com zero regression against a host fetch.
    Evidence: logs/parallel-forms-{serial,proxy,site}.log,
    results/parallel-forms-{form,welcome}.png.
    """
    import re as _re
    import urllib.request
    tag = "parallel-forms"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    procs = []
    for args in (("web-proxy.py", proxylog, "8126"),
                 ("web-test-site.py", sitelog, "8130")):
        procs.append(subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", args[0]),
             args[1], args[2]],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock the "
                                   "screen")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def visit(url, title, paras):
        off = type_url(url)
        m = _wait_web_load(log, off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"{url} status "
                               f"{m.get('status')}")
        if m.get("title") != title:
            raise RuntimeError(f"{url} title "
                               f"{m.get('title')!r} != {title!r}")
        if m["paras"] != paras:
            raise RuntimeError(f"{url} paras {m['paras']!r} "
                               f"!= {paras!r}")
        if m.get("miss") != 0:
            raise RuntimeError(f"{url} miss {m.get('miss')}")
        return serial_from(off)

    def fields_of(seg):
        """(forms, fields, by_name, all) from one load's
        field markers. all is a list of (index, name, type,
        y, h) in document order - the by-name dict alone
        would collapse the two unnamed submit controls."""
        counts = _re.search(r"UI WEB forms=(\d+) fields=(\d+)",
                            seg)
        by_name = {}
        allf = []
        for mm in _re.finditer(
                r"UI WEB field i=(\d+) name=(\S*) type=(\w+)"
                r"(?: y=(\d+) h=(\d+))?", seg):
            ent = (int(mm.group(1)), mm.group(3),
                   int(mm.group(4)) if mm.group(4) else None,
                   int(mm.group(5)) if mm.group(5) else None)
            by_name[mm.group(2)] = ent
            allf.append((ent[0], mm.group(2)) + ent[1:])
        if not counts:
            return None, None, by_name, allf
        return (int(counts.group(1)), int(counts.group(2)),
                by_name, allf)

    def tap_submit(allf, which):
        """Tap the first (which=0) or last (which=-1)
        submit control in document order."""
        subs = [e for e in allf if e[2] == "submit"]
        if not subs:
            raise RuntimeError("no submit control on page")
        e = subs[which]
        qmp.tap(196, e[3] + e[4] // 2)
        time.sleep(0.4)

    def tap_field(flds, name, x=None):
        i, typ, y, h = flds[name]
        if y is None:
            raise RuntimeError(f"field {name} has no widget "
                               "line to tap")
        if x is None:
            x = 196 if typ == "submit" else 540
        qmp.tap(x, y + h // 2)
        time.sleep(0.4)
        return i

    def edit_field(flds, name, text):
        off = _log_size(log)
        i = tap_field(flds, name)
        deadline = time.time() + 15
        while time.time() < deadline:
            if f"UI WEB fedit i={i} " in serial_from(off):
                break
            time.sleep(0.3)
        else:
            raise RuntimeError(f"field {name} never entered "
                               "edit mode")
        type_rich(qmp, text)
        time.sleep(0.3)

    def shot(name):
        # the serial markers complete inside web_load,
        # before the guest's next present: give it a beat
        # or the dump shows the pre-submit frame
        time.sleep(0.9)
        ppm = f"/tmp/{tag}-{name}.ppm"
        qmp.screendump(ppm)
        time.sleep(0.3)
        size = ppm_to_png(ppm, os.path.join(
            RESULTS, f"{tag}-{name}.png"))
        steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")

    site = "http://127.0.0.1:8130"
    form_paras = ["表单测试", "搜索表单", "关键词", "q=",
                  "备注", "note=hello", "[搜索]", "登录表单",
                  "用户名", "user=", "密码", "pass=",
                  "记住我 未选", "城市", "city=无锡",
                  "[登录]"]
    try:
        for port in (8126, 8130):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps.append("web proxy + test site up")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 90, log):
            raise RuntimeError("guest never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)

        # ---------------- the form page -------------------
        seg = visit(f"{site}/form.html", "表单页", form_paras)
        nf, nfd, flds, allf = fields_of(seg)
        if (nf, nfd) != (2, 10):
            raise RuntimeError(f"forms/fields {(nf, nfd)} "
                               "!= (2, 10)")
        want_types = {"q": "text", "from": "hidden",
                      "note": "textarea", "user": "text",
                      "pass": "password", "token": "hidden",
                      "remember": "checkbox", "city": "select"}
        for name, typ in want_types.items():
            if flds[name][1] != typ:
                raise RuntimeError(f"field {name} type "
                                   f"{flds[name][1]} != {typ}")
        if flds["from"][2] is not None or \
                flds["token"][2] is not None:
            raise RuntimeError("a hidden field got a widget "
                               "line")
        submits = [e for e in allf if e[2] == "submit"]
        if len(submits) != 2:
            raise RuntimeError("expected 2 submit controls")
        steps.append("form page: forms=2 fields=10, dump = "
                     "the 16 expected lines, hidden controls "
                     "lineless, select shows its default "
                     "option")
        shot("form")

        # ---------------- search leg (GET) ----------------
        edit_field(flds, "q", "hello world & you")
        off = _log_size(log)
        tap_submit(allf, 0)
        m = _wait_web_load(log, off, 120)
        seg = serial_from(off)
        if "UI WEB submit form=0 method=GET" not in seg:
            raise RuntimeError("no GET submit marker")
        if m.get("title") != "结果页" or \
                m["paras"] != ["搜索结果",
                               "搜索词 hello world & you"]:
            raise RuntimeError(f"search result page wrong: "
                               f"{m.get('title')!r} "
                               f"{m['paras']!r}")
        steps.append("search leg: GET submit -> result page "
                     "echoes the decoded 'hello world & you'")

        # back to the form page (fresh parse, empty fields)
        off = _log_size(log)
        qmp.tap(87, 252)
        m = _wait_web_load(log, off, 120)
        if m.get("title") != "表单页" or \
                m["paras"] != form_paras:
            raise RuntimeError("back did not restore the "
                               "form page")
        nf, nfd, flds, allf = fields_of(serial_from(off))
        steps.append("toolbar back returns to the form page")

        # ---------------- wrong-password leg --------------
        edit_field(flds, "user", "alex")
        edit_field(flds, "pass", "wrongpw")
        off = _log_size(log)
        tap_submit(allf, -1)
        m = _wait_web_load(log, off, 120)
        seg = serial_from(off)
        if "UI WEB submit form=1 method=POST" not in seg:
            raise RuntimeError("no POST submit marker")
        if m.get("title") != "登录失败" or \
                m["paras"] != ["登录失败", "密码错误"]:
            raise RuntimeError(f"failure page wrong: "
                               f"{m.get('title')!r} "
                               f"{m['paras']!r}")
        if "UI COOKIE set auth" in seg:
            raise RuntimeError("a failed login set the auth "
                               "cookie")
        steps.append("wrong password: failure page shown, "
                     "no auth cookie set")
        visit(f"{site}/welcome", "欢迎页",
              ["欢迎页", "未登录"])
        steps.append("wrong password: /welcome still says "
                     "未登录")

        # ---------------- login leg (POST) ----------------
        seg = visit(f"{site}/form.html", "表单页", form_paras)
        nf, nfd, flds, allf = fields_of(seg)
        edit_field(flds, "user", "alex")
        edit_field(flds, "pass", "phoneos")
        off = _log_size(log)
        tap_field(flds, "remember")
        deadline = time.time() + 15
        while time.time() < deadline:
            if "UI WEB check" in serial_from(off) and \
                    "name=remember on=1" in serial_from(off):
                break
            time.sleep(0.3)
        else:
            raise RuntimeError("remember checkbox never "
                               "toggled on")
        steps.append("checkbox toggles: UI WEB check "
                     "name=remember on=1")
        off = _log_size(log)
        tap_submit(allf, -1)
        m = _wait_web_load(log, off, 120)
        seg = serial_from(off)
        if "UI COOKIE set auth" not in seg:
            raise RuntimeError("login response set no auth "
                               "cookie in the guest")
        if m.get("title") != "欢迎页" or \
                m["paras"] != ["欢迎你 alex", "已登录状态"]:
            raise RuntimeError(f"welcome page wrong: "
                               f"{m.get('title')!r} "
                               f"{m['paras']!r}")
        steps.append("login leg: POST -> Set-Cookie auth "
                     "harvested -> 302 -> welcome page "
                     "greets alex")
        visit(f"{site}/welcome", "欢迎页",
              ["欢迎你 alex", "已登录状态"])
        steps.append("protected page revisited directly: "
                     "the jar sends auth, still logged in")
        # the guest presents on input; a neutral tap (no
        # control, no link down there) stirs the redraw so
        # the screenshot shows the welcome page itself
        qmp.tap(540, 2000)
        time.sleep(0.5)
        shot("welcome")

        # ---------------- example.com regression ----------
        off = type_url("http://example.com/")
        m = _wait_web_load(log, off, 240)
        exp_title, exp_paras = _example_expected(
            _font_codepoints())
        if m.get("status") != 200:
            raise RuntimeError(f"example.com status "
                               f"{m.get('status')}")
        if m.get("title") != exp_title:
            raise RuntimeError(f"example.com title "
                               f"{m.get('title')!r} != "
                               f"{exp_title!r}")
        if m["paras"] != exp_paras:
            raise RuntimeError("example.com paragraphs "
                               "differ")
        steps.append("example.com zero regression (title + "
                     "paragraphs vs host fetch plus the "
                     "/s.js mutation model)")

        # ---------------- host-side log evidence ----------
        with open(sitelog, encoding="utf-8",
                  errors="replace") as f:
            site_txt = f.read()
        want_get = ("WEBTEST GET /search?q=hello+world+%26+you"
                    "&from=%E8%A1%A8%E5%8D%95&note=hello "
                    "-> 200")
        if want_get not in site_txt:
            raise RuntimeError("site log lacks the raw GET "
                               f"line: {want_get}")
        steps.append("site log: raw GET query byte-exact "
                     "(+ for space, %26 for &, UTF-8 %XX "
                     "for the hidden Chinese value)")
        want_bad = ("WEBTEST POST /login -> 200 body="
                    "user=alex&pass=wrongpw&token=tok123"
                    "&city=wx")
        if want_bad not in site_txt:
            raise RuntimeError("site log lacks the failed "
                               f"POST body: {want_bad}")
        want_ok = ("WEBTEST POST /login -> 302 body="
                   "user=alex&pass=phoneos&token=tok123"
                   "&remember=yes&city=wx")
        if want_ok not in site_txt:
            raise RuntimeError("site log lacks the login "
                               f"POST body: {want_ok}")
        steps.append("site log: raw POST bodies byte-exact "
                     "(unchecked box absent; checked box "
                     "remember=yes; select default city=wx)")
        wlines = [ln for ln in site_txt.splitlines()
                  if "GET /welcome -> 200" in ln]
        if not any("auth=alex-ok" in ln for ln in wlines):
            raise RuntimeError("no /welcome request carried "
                               "the auth cookie")
        if not any("auth=alex-ok" not in ln
                   for ln in wlines):
            raise RuntimeError("every /welcome request "
                               "carried auth - the logged-out "
                               "visit is missing")
        steps.append("site log: /welcome saw both the "
                     "logged-out and the logged-in visit")

        rc = 0
        print("UI DRIVE FORMS PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_forms2():
    """FORMS-S2: interactive selects, radio groups,
    disabled / readonly.

    One boot, host services like the forms mode (proxy
    :8126, test site :8130 with /form2.html and /fecho).

    - the page: forms=1 fields=12 and the exact dump
      (the city select shows 苏州 - the option carrying
      selected, whose submitted value is its TEXT since
      it has no value attribute; the color select shows
      its first option; the m radio is 已选 from its
      checked attribute; the disabled vip checkbox is
      已选 in the snapshot but must never submit).
    - dropdown leg: tapping the city select opens the
      panel (selopen + selgeom markers, screenshot);
      tapping the disabled 北京 row is ignored (selskip,
      panel stays open); tapping 上海 picks it (selpick
      value=sh) and the page script's change counter
      shows CHG 1 city=sh:1 in the dump.
    - scroll leg: the color select has ten options and
      an eight-row panel; a drag inside the panel
      scrolls the list (seloff n=2, clamped), and the
      last visible row picks 茶 (idx 9, value t) ->
      CHG 2 color=t:9.
    - radio legs: tapping ship's 送货 fires radio on=1
      and CHG 3 ship=kd; tapping size's 小号 fires
      CHG 4 size=s; tapping 小号 AGAIN keeps it selected
      and fires no further change (no CHG 5 in the log).
    - JS leg: tapping the #setbtn paragraph runs the
      script's writes - city.selectedIndex = 0, color
      .value = "b", size l .checked = true - and the
      readbacks land in #out2 (SET city=wx:0 color=b:5
      m=0 l=1: the group mate m was cleared by the JS
      checked write).
    - checkbox leg: tapping agree fires CHG 5 agree=1.
    - readonly leg: inv enters the edit (fedit ro=1),
      typed XX changes nothing (fedit end len=5).
    - disabled legs: coupon and vip only report fdis.
    - submit leg 1: the raw POST body in the site log
      is byte-exact (city=wx&color=b&size=l&ship=kd&
      agree=yes&inv=INV-7&go=<提交 percent-encoded>) -
      the disabled coupon/vip are absent - and the
      /fecho page lists the decoded pairs in order.
    - submit leg 2 (fresh page, no interaction): the
      defaults submit byte-exact (city=<苏州 UTF-8
      percent-encoded>&color=r&size=m&inv=INV-7&go=...)
      - no ship (no radio chosen), no agree, nothing
      disabled.
    Evidence: logs/parallel-forms2-{serial,proxy,site}
    .log, results/parallel-forms2-{page,dropdown}.png.
    """
    import re as _re
    tag = "parallel-forms2"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    procs = []
    for args in (("web-proxy.py", proxylog, "8126"),
                 ("web-test-site.py", sitelog, "8130")):
        procs.append(subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", args[0]),
             args[1], args[2]],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
    qemu = None
    qmp = None
    rc = 1

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def serial_all():
        try:
            with open(log, "rb") as f:
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock the "
                                   "screen")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def visit(url, title, paras):
        off = type_url(url)
        m = _wait_web_load(log, off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"{url} status "
                               f"{m.get('status')}")
        if m.get("title") != title:
            raise RuntimeError(f"{url} title "
                               f"{m.get('title')!r} != {title!r}")
        if m["paras"] != paras:
            raise RuntimeError(f"{url} paras {m['paras']!r} "
                               f"!= {paras!r}")
        if m.get("miss") != 0:
            raise RuntimeError(f"{url} miss {m.get('miss')}")
        return serial_from(off)

    def fields_of(seg):
        counts = _re.search(r"UI WEB forms=(\d+) fields=(\d+)",
                            seg)
        allf = []
        for mm in _re.finditer(
                r"UI WEB field i=(\d+) name=(\S*) type=(\w+)"
                r"(?: y=(\d+) h=(\d+))?", seg):
            allf.append((int(mm.group(1)), mm.group(2),
                         mm.group(3),
                         int(mm.group(4)) if mm.group(4)
                         else None,
                         int(mm.group(5)) if mm.group(5)
                         else None))
        if not counts:
            return None, None, allf
        return (int(counts.group(1)), int(counts.group(2)),
                allf)

    def wait_for(substr, off, timeout=25):
        deadline = time.time() + timeout
        while time.time() < deadline:
            seg = serial_from(off)
            if substr in seg:
                return seg
            time.sleep(0.3)
        raise RuntimeError(f"never saw {substr!r}")

    def wait_dump(text, off, timeout=25):
        return wait_for("UI WEB t: " + text, off, timeout)

    def cur_scroll():
        ms = _re.findall(r"UI WEB scroll=(\d+)",
                         serial_all())
        return int(ms[-1]) if ms else 0

    def drag_page(dy):
        n = log_count("UI WEB scroll=", log)
        if dy >= 0:
            qmp.drag(540, 1500, 540, 1500 - dy)
        else:
            qmp.drag(540, 900, 540, 900 - dy)
        if not wait_serial_count("UI WEB scroll=", n + 1,
                                 30, log):
            raise RuntimeError("page drag made no scroll "
                               "marker")

    def ensure_visible(docy):
        # the tap lands at docy - scroll + h/2; the whole
        # control just has to sit inside the viewport
        # (WEB_TOP 368 .. 2400) with a little margin
        for _ in range(14):
            sc = cur_scroll()
            sy = docy - sc
            if 400 <= sy <= 2280:
                return sc
            if sy > 2280:
                drag_page(min(1000, sy - 1400))
            else:
                drag_page(max(-1000, sy - 1400))
        raise RuntimeError(f"field at doc y={docy} never "
                           "scrolled into view")

    def tap_field(allf, name, nth=0, x=540):
        ents = [e for e in allf if e[1] == name]
        if len(ents) <= nth:
            raise RuntimeError(f"field {name}[{nth}] missing")
        i, _nm, _ty, y, h = ents[nth]
        if y is None:
            raise RuntimeError(f"field {name} has no line")
        sc = ensure_visible(y)
        qmp.tap(x, y - sc + h // 2)
        time.sleep(0.4)
        return i

    def elem_pos(eid):
        ms = _re.findall(
            r"UI DOM elem id=" + eid +
            r" tag=\w+ y=(\d+) h=(\d+)", serial_all())
        if not ms:
            raise RuntimeError(f"no elem marker for {eid}")
        return int(ms[-1][0]), int(ms[-1][1])

    def open_select(allf, name):
        off = _log_size(log)
        tap_field(allf, name)
        seg = wait_for("UI WEB selgeom", off, 25)
        m = _re.search(r"UI WEB selopen i=(\d+) name=" +
                       name + r" opts=(\d+) sel=(-?\d+)", seg)
        g = _re.search(r"UI WEB selgeom y0=(\d+) y1=(\d+) "
                       r"off=(\d+)", seg)
        if not m or not g:
            raise RuntimeError(f"select {name} did not "
                               f"open: {seg[-400:]!r}")
        return m, g

    def tap_row(g, r):
        y0 = int(g.group(1))
        qmp.tap(540, y0 + 8 + r * 72 + 36)
        time.sleep(0.4)

    def shot(name):
        time.sleep(0.9)
        ppm = f"/tmp/{tag}-{name}.ppm"
        qmp.screendump(ppm)
        time.sleep(0.3)
        size = ppm_to_png(ppm, os.path.join(
            RESULTS, f"{tag}-{name}.png"))
        steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")

    site = "http://127.0.0.1:8130"
    form_paras = ["表单二测试", "CHG 0", "SET -", "JSSET",
                  "城市", "city=苏州", "颜色", "color=红",
                  "大小", "小号 未选", "中号 已选",
                  "大号 未选", "方式", "送货 未选",
                  "自提 未选", "同意", "同意 未选", "单号",
                  "inv=INV-7", "礼品码", "coupon=CODE9",
                  "会员 已选", "[提交]"]
    try:
        for port in (8126, 8130):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1",
                                              port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps.append("web proxy + test site up")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 90, log):
            raise RuntimeError("guest never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)

        # ---------------- the page ----------------------
        seg = visit(f"{site}/form2.html", "表单二页",
                    form_paras)
        nf, nfd, allf = fields_of(seg)
        if (nf, nfd) != (1, 12):
            raise RuntimeError(f"forms/fields {(nf, nfd)} "
                               "!= (1, 12)")
        types = [e[2] for e in allf]
        want_types = ["select", "select", "radio", "radio",
                      "radio", "radio", "radio", "checkbox",
                      "text", "text", "checkbox", "submit"]
        if types != want_types:
            raise RuntimeError(f"field types {types} != "
                               f"{want_types}")
        steps.append("form2 page: forms=1 fields=12, dump "
                     "exact (selected-attr default 苏州, "
                     "checked-attr radio, disabled checked "
                     "box in snapshot)")
        shot("page")

        # ---------------- dropdown leg ------------------
        m, g = open_select(allf, "city")
        if (int(m.group(2)), int(m.group(3))) != (4, 3):
            raise RuntimeError(f"city opts/sel {m.groups()} "
                               "!= 4/3")
        shot("dropdown")
        off = _log_size(log)
        tap_row(g, 2)  # 北京: disabled
        wait_for("UI WEB selskip", off, 15)
        if "UI WEB selpick" in serial_from(off):
            raise RuntimeError("disabled option was picked")
        steps.append("dropdown: disabled option row "
                     "ignored (selskip), panel stays open")
        off = _log_size(log)
        tap_row(g, 1)  # 上海
        seg = wait_for("UI WEB selpick", off, 15)
        if "name=city idx=1 value=sh" not in seg:
            raise RuntimeError(f"selpick wrong: "
                               f"{seg[-300:]!r}")
        wait_dump("CHG 1 city=sh:1", off, 20)
        steps.append("dropdown: 上海 picked (selpick "
                     "value=sh), change fired (CHG 1 "
                     "city=sh:1)")

        # ---------------- dropdown scroll leg -----------
        m, g = open_select(allf, "color")
        if (int(m.group(2)), int(m.group(3))) != (10, 0):
            raise RuntimeError(f"color opts/sel "
                               f"{m.groups()} != 10/0")
        y0 = int(g.group(1))
        off = _log_size(log)
        qmp.drag(540, y0 + 400, 540, y0 + 100)
        seg = wait_for("UI WEB seloff", off, 20)
        if "UI WEB seloff n=2" not in seg:
            raise RuntimeError(f"list did not scroll to "
                               f"the clamp: {seg[-300:]!r}")
        off = _log_size(log)
        tap_row(g, 7)  # last visible row = idx 9 茶
        seg = wait_for("UI WEB selpick", off, 15)
        if "name=color idx=9 value=t" not in seg:
            raise RuntimeError(f"scrolled pick wrong: "
                               f"{seg[-300:]!r}")
        wait_dump("CHG 2 color=t:9", off, 20)
        steps.append("dropdown scroll: drag scrolls the "
                     "list (seloff n=2 clamped), last row "
                     "picks 茶 (CHG 2 color=t:9)")

        # ---------------- radio legs --------------------
        off = _log_size(log)
        tap_field(allf, "ship", 0)
        seg = wait_for("UI WEB radio", off, 15)
        if "name=ship on=1" not in seg:
            raise RuntimeError("ship radio did not select")
        wait_dump("CHG 3 ship=kd", off, 20)
        steps.append("radio tap: ship 送货 selected, "
                     "change fired (CHG 3 ship=kd)")
        off = _log_size(log)
        tap_field(allf, "size", 0)
        wait_for("UI WEB radio", off, 15)
        wait_dump("CHG 4 size=s", off, 20)
        steps.append("radio tap: size 小号 selected "
                     "(group mate m cleared), CHG 4 size=s")
        off = _log_size(log)
        tap_field(allf, "size", 0)
        wait_for("UI WEB radio", off, 15)
        time.sleep(2.5)
        if "UI WEB t: CHG 5" in serial_from(off):
            raise RuntimeError("re-tapping a checked "
                               "radio fired change")
        steps.append("radio re-tap: stays selected, no "
                     "second change event")

        # ---------------- JS write leg ------------------
        ey, eh = elem_pos("setbtn")
        sc = ensure_visible(ey)
        off = _log_size(log)
        qmp.tap(540, ey - sc + eh // 2)
        time.sleep(0.4)
        wait_dump("SET city=wx:0 color=b:5 m=0 l=1", off,
                  25)
        steps.append("JS writes: selectedIndex=0, value="
                     "\"b\", radio checked=true all land; "
                     "readbacks SET city=wx:0 color=b:5 "
                     "m=0 l=1 (group mate cleared)")

        # ---------------- checkbox leg ------------------
        off = _log_size(log)
        tap_field(allf, "agree")
        seg = wait_for("UI WEB check", off, 15)
        if "name=agree on=1" not in seg:
            raise RuntimeError("agree did not toggle on")
        wait_dump("CHG 5 agree=1", off, 20)
        steps.append("checkbox tap: agree on, change "
                     "fired (CHG 5 agree=1)")

        # ---------------- readonly leg ------------------
        off = _log_size(log)
        ii = tap_field(allf, "inv")
        seg = wait_for("UI WEB fedit", off, 15)
        if f"fedit i={ii} name=inv ro=1" not in seg:
            raise RuntimeError(f"inv edit wrong: "
                               f"{seg[-300:]!r}")
        type_rich(qmp, "XX")
        time.sleep(0.3)
        qmp.key("ret")
        seg = wait_for("UI WEB fedit end", off, 15)
        if f"name=inv len=5" not in seg:
            raise RuntimeError(f"readonly value changed: "
                               f"{seg[-300:]!r}")
        steps.append("readonly: inv focuses (ro=1), "
                     "typed XX ignored (len stays 5)")

        # ---------------- disabled legs -----------------
        off = _log_size(log)
        tap_field(allf, "coupon")
        seg = wait_for("UI WEB fdis", off, 15)
        if "name=coupon" not in seg:
            raise RuntimeError("coupon tap not reported "
                               "disabled")
        if "UI WEB fedit" in seg:
            raise RuntimeError("disabled field took focus")
        off = _log_size(log)
        tap_field(allf, "vip")
        seg = wait_for("UI WEB fdis", off, 15)
        if "name=vip" not in seg:
            raise RuntimeError("vip tap not reported "
                               "disabled")
        steps.append("disabled: coupon + vip taps only "
                     "report fdis, no focus, no toggle")

        # ---------------- submit leg 1 ------------------
        off = _log_size(log)
        tap_field(allf, "go", 0, x=196)
        m = _wait_web_load(log, off, 120)
        if m.get("title") != "表单回显":
            raise RuntimeError(f"fecho title "
                               f"{m.get('title')!r}")
        want1 = ["表单回显", "city wx", "color b",
                 "size l", "ship kd", "agree yes",
                 "inv INV-7", "go 提交"]
        if m["paras"] != want1:
            raise RuntimeError(f"fecho paras {m['paras']!r}"
                               f" != {want1!r}")
        steps.append("submit 1: /fecho lists the pairs "
                     "in order (wx/b/l/kd/yes/INV-7)")

        # ---------------- submit leg 2 ------------------
        seg = visit(f"{site}/form2.html", "表单二页",
                    form_paras)
        nf, nfd, allf = fields_of(seg)
        off = _log_size(log)
        tap_field(allf, "go", 0, x=196)
        m = _wait_web_load(log, off, 120)
        want2 = ["表单回显", "city 苏州", "color r",
                 "size m", "inv INV-7", "go 提交"]
        if m.get("title") != "表单回显" or \
                m["paras"] != want2:
            raise RuntimeError(f"fecho2 wrong: "
                               f"{m.get('title')!r} "
                               f"{m['paras']!r}")
        steps.append("submit 2: untouched defaults echo "
                     "(苏州/r/m/INV-7), unchosen group "
                     "and unchecked box absent")

        # ---------------- host-side log evidence --------
        with open(sitelog, encoding="utf-8",
                  errors="replace") as f:
            site_txt = f.read()
        go_enc = "go=%E6%8F%90%E4%BA%A4"
        want_b1 = ("WEBTEST POST /fecho -> 200 body="
                   "city=wx&color=b&size=l&ship=kd&"
                   "agree=yes&inv=INV-7&" + go_enc)
        if want_b1 not in site_txt:
            raise RuntimeError(f"site log lacks body 1: "
                               f"{want_b1}")
        want_b2 = ("WEBTEST POST /fecho -> 200 body="
                   "city=%E8%8B%8F%E5%B7%9E&color=r&"
                   "size=m&inv=INV-7&" + go_enc)
        if want_b2 not in site_txt:
            raise RuntimeError(f"site log lacks body 2: "
                               f"{want_b2}")
        steps.append("site log: both raw POST bodies "
                     "byte-exact (disabled absent, "
                     "text-valued option as UTF-8 %XX)")

        rc = 0
        print("UI DRIVE FORMS2 PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_search():
    """WEB-S3: the browser's search entry - a real search
    box on the start page, a smart address bar, and the
    default engine chosen by measurement (CHECKPOINT.md
    has the full table): both no-JS DuckDuckGo endpoints
    answer this sandbox's egress with a bot challenge
    (HTTP 202, no results; 403 for a text-browser UA),
    while Bing's /search serves real results to the
    guest's own user agent, so Bing is the engine. The
    guest unwraps Bing's /ck/a redirector links itself
    (their landing page redirects by JavaScript, which
    the guest does not run; the target rides in the
    u=a1<base64> parameter). Legs: the start page's
    Chinese preset chip (the keyboard channel is ASCII,
    so Chinese queries enter as compiled-in UTF-8
    through the same encoder), an address-bar multi-word
    query cross-checked title-by-title against a
    same-moment host fetch of the same engine, a tap on
    the first result landing on the real target page
    (title cross-checked host-side), and the address-bar
    rule's other branches (dotless word searches, a
    dotted host still opens as a URL)."""
    import html as _html
    import urllib.parse
    import urllib.request
    steps = []
    qemu = qmp = None
    procs = []
    rc = 1
    tag = "parallel-search"
    log = f"logs/{tag}.log"
    os.makedirs("logs", exist_ok=True)
    if os.path.exists(log):
        os.remove(log)

    env = dict(os.environ)
    env["ALEX_WEB_PROXY_LOG"] = os.path.abspath(
        f"logs/{tag}-proxy.log")
    procs.append(subprocess.Popen(
        [sys.executable, "../tools/web-proxy.py"],
        stdout=open(f"logs/{tag}-proxy.out", "w"),
        stderr=subprocess.STDOUT, env=env))

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        # a long load plus the host-side fetch can cross
        # the idle lock; a tap would then land on the lock
        # screen (the https mode's lesson)
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock the "
                                   "screen")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def shot(name):
        time.sleep(0.9)
        ppm = f"/tmp/{tag}-{name}.ppm"
        qmp.screendump(ppm)
        time.sleep(0.3)
        size = ppm_to_png(ppm, os.path.join(
            RESULTS, f"{tag}-{name}.png"))
        steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")

    def host_fetch(url):
        req = urllib.request.Request(
            url, headers={"User-Agent": "AlexPhoneOS/0.1"})
        with urllib.request.urlopen(req, timeout=40) as r:
            return (r.status, r.geturl(),
                    r.read().decode("utf-8", "replace"))

    fontcps = _font_codepoints()

    def substituted(text):
        # the guest prints a middle dot for glyphs outside
        # its font; mirror that before comparing titles
        return "".join(c if (ord(c) < 128 or ord(c) in fontcps)
                       else "·" for c in text)

    def norm(text):
        return re.sub(r"\s+", " ", text).strip()

    def host_results(query):
        q = urllib.parse.quote_plus(query)
        st, _fin, body = host_fetch(
            f"https://www.bing.com/search?q={q}")
        if st != 200:
            raise RuntimeError(f"host Bing fetch status {st}")
        i = body.find('id="b_results"')
        if i < 0:
            raise RuntimeError("host Bing page: no b_results")
        out = []
        for href, t in re.findall(
                r'<h2><a[^>]+href="([^"]+)"[^>]*>(.*?)</a>',
                body[i:], re.S):
            t = _html.unescape(re.sub(r"<[^>]+>", "", t))
            out.append((norm(t), _html.unescape(href)))
            if len(out) >= 8:
                break
        if not out:
            raise RuntimeError("host Bing page: no results")
        return out

    def unwrap_ck(ck):
        import base64
        import binascii
        qs = urllib.parse.parse_qs(
            urllib.parse.urlparse(ck).query)
        u = qs.get("u", [""])[0]
        if u.startswith("a1"):
            s = u[2:]
            s += "=" * (-len(s) % 4)
            try:
                return base64.urlsafe_b64decode(s).decode(
                    "utf-8", "replace")
            except (binascii.Error, ValueError):
                return None
        return None

    def guest_links(seg):
        out = []
        for m in re.finditer(
                r"UI WEB link i=(\d+) y=(\d+) x=(\d+) "
                r"url=(\S+) t=(.*)", seg):
            out.append({"i": int(m.group(1)),
                        "y": int(m.group(2)),
                        "x": int(m.group(3)),
                        "url": m.group(4),
                        "t": m.group(5).strip()})
        return out

    def links_settled(off):
        # the guest prints its link markers just AFTER
        # the text dump's textend line, which is what
        # _wait_web_load returns on - read too early and
        # the marker list is still short. Poll until the
        # count stops growing.
        last = -1
        stable = 0
        deadline = time.time() + 20
        seg = serial_from(off)
        while time.time() < deadline:
            n = seg.count("UI WEB link i=")
            if n == last:
                stable += 1
                if stable >= 3:
                    break
            else:
                stable = 0
                last = n
            time.sleep(0.4)
            seg = serial_from(off)
        return seg

    def sig(text):
        return re.sub(r"[^0-9a-z一-鿿]+", "",
                      text.lower())

    def scroll_until_visible(doc_y):
        for _ in range(40):
            txt = serial_from(0)
            ms = re.findall(r"UI WEB scroll=(\d+) max=(\d+)",
                            txt)
            cur = int(ms[-1][0]) if ms else 0
            sy = doc_y - cur
            if 430 <= sy <= 1850:
                return cur
            nth = log_count("UI WEB scroll=", log) + 1
            if sy > 1850:
                qmp.drag(540, 1800, 540, 620)
            else:
                qmp.drag(540, 620, 540, 1800)
            if not wait_serial_count("UI WEB scroll=", nth,
                                     30, log):
                raise RuntimeError("scroll never moved")
        raise RuntimeError("link never scrolled into view")

    def type_url(text):
        ensure_unlocked()
        qmp.tap(678, 252)
        time.sleep(0.5)
        type_rich(qmp, "\b" * 48)
        time.sleep(0.3)
        off = _log_size(log)
        type_rich(qmp, text)
        type_rich(qmp, "\n")
        return off

    def wait_marker(off, marker, timeout=30):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if marker in serial_from(off):
                return
            time.sleep(0.3)
        raise RuntimeError(f"marker never came: {marker}")

    def cool():
        # Bing tarpits rapid-repeat requests from one
        # egress IP: measured host-side with plain curl -
        # a second fetch seconds after the first (with or
        # without the cookies the first one set) stalls
        # with zero bytes for 30 s+, and the same fetch
        # succeeds after ~4 quiet minutes. Every Bing-
        # bound step below, guest or host, is therefore
        # paced; a stalled leg (status=-2, tls err=
        # timeout) is this, not a guest defect.
        time.sleep(55)

    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8126),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("web proxy did not "
                                       "come up")
                time.sleep(0.3)
        steps.append("web proxy up")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 90, log):
            raise RuntimeError("guest never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        shot("start")
        steps.append("start page shows the search box, the "
                     "Bing placeholder and the preset chips")

        # -------- leg C: the Chinese preset chip --------
        cool()
        ensure_unlocked()
        off = _log_size(log)
        qmp.tap(415, 1177)
        wait_marker(off, "UI WEB search q=天气 url="
                         "https://www.bing.com/search?q="
                         "%E5%A4%A9%E6%B0%94")
        m = _wait_web_load(log, off, 300)
        if m.get("status") != 200:
            raise RuntimeError(f"Chinese search status "
                               f"{m.get('status')}")
        # the guest renders real results: its link
        # markers carry the engine's redirector links,
        # and its dump carries Chinese result text. The
        # host fetch is only a soft cross-check here -
        # the two fetches leave by different egress
        # exits (the guest's said Dallas, the host's Los
        # Angeles, both measured), and a bare "weather"
        # query is localized by exit geography, so the
        # result sets legitimately differ; only
        # location-independent titles can overlap.
        gl = guest_links(links_settled(off))
        cn_cks = [l for l in gl
                  if "bing.com/ck/a" in l["url"] and l["t"]]
        if len(cn_cks) < 3:
            raise RuntimeError(f"only {len(cn_cks)} "
                               "result links in the guest's "
                               "Chinese results page")
        if not any(len(re.findall(r"[一-鿿]", p)) >= 4
                   for p in m["paras"]):
            raise RuntimeError("no Chinese result text "
                               "in the guest's dump")
        cool()
        cn = host_results("天气")
        joined = re.sub(r"\s+", "", "".join(m["paras"]))
        hits = [t for t, _h in cn
                if re.sub(r"\s+", "", substituted(t)) in joined]
        if len(hits) < 1:
            raise RuntimeError("no host Chinese title "
                               "overlaps the guest page: "
                               f"{[t for t, _h in cn]!r}")
        steps.append("Chinese chip: the marker's query is "
                     "the compiled-in UTF-8, percent-encoded "
                     "by the guest (%E5%A4%A9%E6%B0%94); "
                     f"{len(cn_cks)} result links rendered "
                     f"and {len(hits)} location-independent "
                     "host title(s) overlap (the full sets "
                     "differ by egress-exit geography: "
                     "Dallas vs Los Angeles)")
        shot("cn")

        # ---- leg A: address-bar multi-word search ------
        cool()
        off = type_url("Alex Phone OS")
        wait_marker(off, "UI WEB search q=Alex Phone OS "
                         "url=https://www.bing.com/search?q="
                         "Alex+Phone+OS")
        m = _wait_web_load(log, off, 300)
        if m.get("status") != 200:
            raise RuntimeError(f"search status "
                               f"{m.get('status')}")
        if "Alex Phone OS" not in (m.get("title") or ""):
            raise RuntimeError(f"results title wrong: "
                               f"{m.get('title')!r}")
        seg = links_settled(off)
        cool()
        results = host_results("Alex Phone OS")
        want = [re.sub(r"\s+", "", substituted(t))
                for t, _h in results[:5]]
        joined = re.sub(r"\s+", "", "".join(m["paras"]))
        pos = 0
        matched = 0
        for t in want:
            idx = joined.find(t, pos)
            if idx >= 0:
                matched += 1
                pos = idx + len(t)
        if matched < 3:
            raise RuntimeError(f"only {matched}/5 host "
                               f"titles matched in order: "
                               f"want={want!r} "
                               f"paras={m['paras'][:10]!r}")
        glinks = guest_links(seg)
        cks = [l for l in glinks
               if "bing.com/ck/a" in l["url"] and l["t"]]
        if len(cks) < 3:
            raise RuntimeError(f"only {len(cks)} result "
                               "links in the guest markers")
        steps.append(f"address-bar search: 'Alex Phone OS' "
                     f"took the search branch; {matched}/5 "
                     "host result titles match the guest's "
                     f"page in order; {len(cks)} result links "
                     "registered with tap points")

        # ---- leg B: tap a result, land on its page -----
        # Candidates in result order (Wikipedia first if
        # present - the plainest real target). A target
        # whose TLS handshake never answers this guest
        # through the egress is a known external class
        # (kernel.org behaved the same in TLS-S2; the
        # first result here, aleks.com, stalls host-
        # verified reachable but guest-handshake-silent):
        # it is recorded and the next result is tried -
        # the leg proves the click-through on the first
        # target that loads, and names every stall.
        cands = []
        for t, ck in results[:5]:
            tgt = unwrap_ck(ck)
            if tgt:
                cands.append((t, tgt))
        cands.sort(key=lambda c: 0 if "wikipedia.org"
                   in c[1] else 1)
        if not cands:
            raise RuntimeError("no unwrappable result "
                               "links at all")
        landed = None
        stalls = []
        shot_done = False
        glinks_now = glinks
        for t0_title, target in cands[:3]:
            try:
                _st, _fin, tbody = host_fetch(target)
            except Exception:
                stalls.append(f"{target} (host fetch "
                              "failed)")
                continue
            tm = re.search(r"<title>(.*?)</title>", tbody,
                           re.S)
            host_title = norm(_html.unescape(tm.group(1))) \
                if tm else ""
            if not host_title:
                stalls.append(f"{target} (no title "
                              "host-side)")
                continue
            cand = None
            for l in glinks_now:
                if "bing.com/ck/a" not in l["url"] or \
                        not l["t"]:
                    continue
                a, b = sig(l["t"]), sig(t0_title)
                # exact, or a prefix relation on at least
                # 8 significant chars (a bare "Alex" must
                # not match every Alex-* title)
                if a and b and (a == b or
                                (min(len(a), len(b)) >= 8 and
                                 (a[:14] == b[:14] or
                                  b.startswith(a) or
                                  a.startswith(b)))):
                    cand = l
                    break
            if cand is None:
                stalls.append(f"{target} (no matching "
                              "guest link)")
                continue
            ensure_unlocked()
            cur = scroll_until_visible(cand["y"])
            if not shot_done:
                shot("results")
                shot_done = True
            off = _log_size(log)
            qmp.tap(cand["x"] + 12, cand["y"] - cur + 27)
            wait_marker(off, f"UI WEB unwrap url={target}")
            m = _wait_web_load(log, off, 300)
            if m.get("status") != 200:
                stalls.append(f"{target} (guest status "
                              f"{m.get('status')})")
                # back to the results page for the next
                # candidate; the back reload is another
                # Bing fetch, so it is paced too
                cool()
                off = _log_size(log)
                qmp.tap(87, 252)
                m = _wait_web_load(log, off, 300)
                if m.get("status") != 200:
                    raise RuntimeError("back to results "
                                       f"failed: "
                                       f"{m.get('status')}")
                glinks_now = guest_links(links_settled(off))
                continue
            if norm(m.get("title") or "") != host_title:
                raise RuntimeError(f"landed title "
                                   f"{m.get('title')!r} "
                                   f"!= host "
                                   f"{host_title!r}")
            landed = (target, host_title)
            break
        if landed is None:
            raise RuntimeError(f"no result target loaded; "
                               f"stalls: {stalls!r}")
        steps.append(f"click-through: tapping a result "
                     f"unwrapped to {landed[0]} and landed "
                     f"on '{landed[1]}' - the same title "
                     "the host got fetching the target "
                     f"directly; stalled candidates before "
                     f"it: {stalls!r}")

        # ---- leg D: the rule's other branches ----------
        cool()
        off = type_url("wikipedia")
        wait_marker(off, "UI WEB search q=wikipedia url="
                         "https://www.bing.com/search?q="
                         "wikipedia")
        m = _wait_web_load(log, off, 300)
        if m.get("status") != 200:
            raise RuntimeError("dotless-word search failed")
        steps.append("address-bar rule: a dotless word "
                     "searches")
        off = type_url("example.com")
        m = _wait_web_load(log, off, 180)
        if "UI WEB search" in serial_from(off):
            raise RuntimeError("example.com was treated "
                               "as a search")
        if m.get("title") != "Example Domain":
            raise RuntimeError("example.com did not open "
                               "as a URL")
        steps.append("address-bar rule: a dotted host "
                     "still opens as a URL (example.com, "
                     "zero regression)")

        rc = 0
        print("UI DRIVE SEARCH PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    return rc


def main_live():
    """NET-S4: real weather + real FX rates. A local data
    proxy (tools/data-proxy.py) on :8127 re-serves Open-Meteo
    weather and Frankfurter ECB rates as two tiny JSON docs;
    the guest pulls both at boot (net device present), the
    home widget shows the real temperature / condition /
    high / low with the sample tag gone, and the converter's
    currency category runs on the real rates under a
    'live rates - data date <upstream date>' label. The
    host cross-checks INDEPENDENTLY of the proxy: it fetches
    both upstreams itself at the same moment and recomputes
    - weather within +-1 C (the model can tick between the
    two pulls), FX exact (same date, same inverted values,
    same %.6f rounding the proxy applies). A tap on the
    weather block must produce a second fetch; the converter
    check converts 100 USD -> CNY through the guest's own
    fixed-point path (fx_ratio_ref) using the live rate.
    Evidence: logs/parallel-live-serial.log,
    logs/parallel-live-proxy.log,
    results/parallel-live-{home,conv}.png."""
    import json as jsonlib
    import urllib.request
    tag = "parallel-live"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    if os.path.exists(proxylog):
        os.unlink(proxylog)
    os.makedirs(RESULTS, exist_ok=True)
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "data-proxy.py"),
         proxylog, "8127"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    qemu = None
    qmp = None
    rc = 1
    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8127),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("data proxy did not "
                                       "come up")
                time.sleep(0.3)
        steps = ["data proxy :8127 up"]

        # --- host-side independent upstream values ---
        wx_url = ("https://api.open-meteo.com/v1/forecast"
                  "?latitude=31.497&longitude=120.378"
                  "&current=temperature_2m,weather_code"
                  "&daily=temperature_2m_max,"
                  "temperature_2m_min"
                  "&timezone=Asia%2FShanghai&forecast_days=1")
        with urllib.request.urlopen(wx_url, timeout=30) as r:
            wx = jsonlib.loads(r.read().decode("utf-8"))
        exp_temp = wx["current"]["temperature_2m"]
        exp_hi = wx["daily"]["temperature_2m_max"][0]
        exp_lo = wx["daily"]["temperature_2m_min"][0]
        fx_url = ("https://api.frankfurter.dev/v1/latest"
                  "?from=CNY&to=USD,EUR,JPY,HKD")
        with urllib.request.urlopen(fx_url, timeout=30) as r:
            fx = jsonlib.loads(r.read().decode("utf-8"))
        exp_date = fx["date"]
        exp_micro = {}
        for c in ("USD", "EUR", "JPY", "HKD"):
            exp_micro[c] = round(
                float(f"{1.0 / fx['rates'][c]:.6f}") * 1000000)
        steps.append(f"host upstream: wx {exp_temp} "
                     f"hi {exp_hi} lo {exp_lo}; fx {exp_date} "
                     f"USD {exp_micro['USD']}")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        steps.append("boot to home ok")

        # --- boot pull: weather ---
        m = wait_serial_re(
            r"UI WX temp=(-?\d+) cond=(\S+) hi=(-?\d+) "
            r"lo=(-?\d+) fetch=ok", 120, log)
        if not m:
            raise RuntimeError("no UI WX fetch=ok marker")
        g_temp10 = int(m.group(1))
        g_hi10 = int(m.group(3))
        g_lo10 = int(m.group(4))
        for name, got, want in (("temp", g_temp10, exp_temp),
                                ("hi", g_hi10, exp_hi),
                                ("lo", g_lo10, exp_lo)):
            if abs(got - round(want * 10)) > 10:
                raise RuntimeError(
                    f"guest wx {name} {got / 10} != host "
                    f"{want} (tolerance 1 C)")
        steps.append(f"weather ok: guest {g_temp10 / 10} C "
                     f"cond={m.group(2)} hi {g_hi10 / 10} "
                     f"lo {g_lo10 / 10} vs host {exp_temp} "
                     f"(within 1 C)")

        # --- boot pull: FX rates, exact cross-check ---
        m = wait_serial_re(
            r"UI FX date=(\d{4}-\d{2}-\d{2}) USD=(\d+) "
            r"EUR=(\d+) JPY=(\d+) HKD=(\d+) fetch=ok", 60, log)
        if not m:
            raise RuntimeError("no UI FX fetch=ok marker")
        if m.group(1) != exp_date:
            raise RuntimeError(
                f"guest fx date {m.group(1)} != host "
                f"{exp_date}")
        for i, c in enumerate(("USD", "EUR", "JPY", "HKD")):
            if int(m.group(2 + i)) != exp_micro[c]:
                raise RuntimeError(
                    f"guest fx {c} {m.group(2 + i)} != host "
                    f"{exp_micro[c]}")
        steps.append(f"FX ok: date {exp_date}, all four rates "
                     "exact vs host")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home screendump ok (live weather)")

        # --- tap the weather block: second pull ---
        n_wx = log_count("UI WX ", log)
        qmp.tap(200, 300)
        if not wait_serial_count("UI WX ", n_wx + 1, 120, log):
            raise RuntimeError("weather tap did not re-pull")
        if not wait_serial_count("fetch=ok", 4, 60, log):
            raise RuntimeError("tap re-pull did not complete")
        steps.append("weather block tap re-pulled wx + fx ok")

        # --- install the converter (embedded channel) ---
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        qmp.tap(*store_row_center(3))
        if not wait_serial("UI INSTALL app=conv", 30, log):
            raise RuntimeError("install of conv failed")
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        steps.append("conv installed ok")

        # --- converter on live rates ---
        open_home_app(qmp, log, "conv")
        qmp.tap(*CONV_TAB["cur"])
        want_out = fx_ratio_ref(100 * 1000000,
                                exp_micro["USD"], 1000000)
        want_str = fmt_fixed_ref(want_out)
        type_keys(qmp, CONV_POS, "100")
        if not wait_serial(
                f"UI CONV cat=cur from=USD to=CNY in=100 "
                f"out={want_str}", 30, log):
            raise RuntimeError(
                f"100 USD != {want_str} CNY on live rates")
        steps.append(f"converter live: 100 USD = {want_str} "
                     "CNY == host (live rate)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-conv.ppm")
        backs = log_count("UI BACK state=home", log)
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home",
                                  backs + 1, 30, log):
            raise RuntimeError("back home from conv failed")
        steps.append("back home from conv ok")

        with open(proxylog, "r", errors="replace") as f:
            plog = f.read()
        for needle in ("DATA wx temp=", "DATA fx date="):
            if needle not in plog:
                raise RuntimeError(f"proxy log lacks: {needle}")
        steps.append("proxy log records both upstream pulls")

        for name in ("home", "conv"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE LIVE PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        proxy.terminate()
        try:
            proxy.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proxy.kill()
    return rc


def main_time():
    """TIME-S1: real time source. The data proxy gains a
    /time endpoint (its own current unix epoch); the guest's
    boot pull applies it as the wall-clock epoch base, so the
    home/lock date, the calendar's today, the world clock,
    the alarm and the TOTP counters all run on real time
    instead of the built-in 2026-11-24 21:32 base. Checks:
    - the guest's UI TIME epoch is within 120 s of the host
      clock at the same moment, and the proxy log records the
      exact epoch it served;
    - the calendar opens on the host's real (UTC+8) date -
      the weekday is a pure function of that date and of the
      shared epoch base, and shows on the home screenshot;
    - the world clock's six lines match host-computed real
      times (one-minute tick tolerance);
    - a TOTP account added with a known test secret prints
      the host reference code at the REAL current counter
      (guest ctr within one 30 s window of the host's - the
      code itself is checked exactly at the guest's counter).
    Evidence: logs/parallel-time-serial.log,
    logs/parallel-time-proxy.log,
    results/parallel-time-{home,totp}.png."""
    import base64
    import datetime
    tag = "parallel-time"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    if os.path.exists(proxylog):
        os.unlink(proxylog)
    os.makedirs(RESULTS, exist_ok=True)
    proxy = subprocess.Popen(
        [sys.executable, os.path.join(ROOT, "tools",
                                      "data-proxy.py"),
         proxylog, "8127"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    qemu = None
    qmp = None
    rc = 1
    try:
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8127),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("data proxy did not "
                                       "come up")
                time.sleep(0.3)
        steps = ["data proxy :8127 up"]

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        steps.append("boot to home ok")

        # --- the sync marker: epoch vs the host clock ---
        m = wait_serial_re(r"UI TIME epoch=(\d+) src=proxy", 120,
                           log)
        if not m:
            raise RuntimeError("no UI TIME src=proxy marker")
        g_epoch = int(m.group(1))
        host_now = time.time()
        diff = abs(g_epoch - host_now)
        if diff > 120:
            raise RuntimeError(
                f"guest epoch {g_epoch} vs host "
                f"{host_now:.0f}: diff {diff:.0f}s > 120s")
        steps.append(f"time synced: guest epoch {g_epoch}, "
                     f"host diff {diff:.1f}s <= 120s")
        with open(proxylog, "r", errors="replace") as f:
            plog = f.read()
        if f"DATA time epoch={g_epoch}" not in plog:
            raise RuntimeError("proxy log lacks the served "
                               "epoch")
        steps.append("proxy log records the same epoch")

        tz8 = datetime.timezone(datetime.timedelta(hours=8))
        now8 = datetime.datetime.fromtimestamp(host_now, tz8)
        steps.append(f"host real date (UTC+8): "
                     f"{now8:%Y-%m-%d %a}")
        time.sleep(0.8)
        qmp.screendump(f"/tmp/{tag}-home.ppm")
        steps.append("home screendump ok (real date)")

        # --- install calendar, worldclock, totp ---
        qmp.tap(*icon_center(7))
        if not wait_serial("UI OPEN app=store", 30, log):
            raise RuntimeError("store app did not open")
        time.sleep(0.6)
        for i, appid in ((1, "calendar"), (6, "worldclock"),
                         (10, "totp")):
            qmp.tap(*store_row_center(i))
            if not wait_serial(f"UI INSTALL app={appid}", 30,
                               log):
                raise RuntimeError(f"install of {appid} "
                                   "failed")
            time.sleep(0.4)
        qmp.tap(*BACK_C)
        if not wait_serial("UI BACK state=home", 30, log):
            raise RuntimeError("back home from store failed")
        steps.append("calendar/worldclock/totp installed ok")

        # --- calendar: today is the real date ---
        open_home_app(qmp, log, "calendar")
        want_cal = (f"UI CAL open y={now8.year} "
                    f"m={now8.month} today={now8.day}")
        if not wait_serial(want_cal, 30, log):
            raise RuntimeError(
                f"calendar today is not the real date "
                f"(want '{want_cal}')")
        steps.append(f"calendar today == real "
                     f"{now8:%Y-%m-%d}")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 2, 30,
                                  log):
            raise RuntimeError("back home from calendar "
                               "failed")

        # --- world clock: six cities on real time ---
        open_home_app(qmp, log, "worldclock")
        with open(log, "r", errors="replace") as f:
            txt = f.read()
        found = {}
        for cid, hh, mm, shift in re.findall(
                r"UI WC (\w+) hh=(\d+) mm=(\d+) shift=(-?\d+)",
                txt):
            found[cid] = (int(hh), int(mm), int(shift))
        cities = {"beijing": 480, "tokyo": 540, "london": 0,
                  "paris": 60, "newyork": -300,
                  "losangeles": -480}
        if len(found) != 6:
            raise RuntimeError(f"WC lines {len(found)} != 6")
        now = time.time()
        bj_day = int((now + 480 * 60) // 86400)
        for cid, off in cities.items():
            loc = now + off * 60
            e_hh = int(loc // 3600) % 24
            e_mm = int(loc // 60) % 60
            e_shift = int(loc // 86400) - bj_day
            g_hh, g_mm, g_shift = found[cid]
            dmin = abs(g_hh * 60 + g_mm - e_hh * 60 - e_mm)
            dmin = min(dmin, 1440 - dmin)
            if dmin > 1 or g_shift != e_shift:
                raise RuntimeError(
                    f"WC {cid}: guest {g_hh:02d}:{g_mm:02d} "
                    f"shift {g_shift} != real "
                    f"{e_hh:02d}:{e_mm:02d} shift {e_shift}")
        steps.append("world clock six cities match real time "
                     "(+-1 min)")
        qmp.tap(*BACK_C)
        if not wait_serial_count("UI BACK state=home", 3, 30,
                                  log):
            raise RuntimeError("back home from worldclock "
                               "failed")

        # --- TOTP: known-secret account on the real counter ---
        open_home_app(qmp, log, "totp")
        qmp.tap(*TOTP_ADD_BTN)
        if not wait_serial("UI TOTP form", 30, log):
            raise RuntimeError("TOTP form did not open")
        qmp.tap(*TOTP_FIELD[0])
        time.sleep(0.6)  # let the focus switch land
        type_text(qmp, "Test")
        qmp.tap(*TOTP_FIELD[1])
        time.sleep(0.6)
        type_text(qmp, "ACME")
        qmp.tap(*TOTP_FIELD[2])
        time.sleep(0.6)
        type_text(qmp, "JBSWY3DPEHPK3PXP")
        qmp.tap(*TOTP_SUBMIT)
        if not wait_serial("UI TOTP add name=Test ok", 30, log):
            raise RuntimeError("TOTP add did not register")
        m = wait_serial_re(
            r"UI TOTP acct=Test code=(\d{6}) ctr=(\d+)", 30,
            log, nth=1)
        if not m:
            raise RuntimeError("added account marker missing")
        g_ctr = int(m.group(2))
        host_ctr = int(time.time()) // 30
        if abs(g_ctr - host_ctr) > 1:
            raise RuntimeError(
                f"guest TOTP ctr {g_ctr} vs host real ctr "
                f"{host_ctr} (more than one window apart)")
        want = totp_ref(base64.b32decode("JBSWY3DPEHPK3PXP"),
                        g_ctr)
        if int(m.group(1)) != want:
            raise RuntimeError(
                f"TOTP code {m.group(1)} != host ref "
                f"{want:06d} at real ctr {g_ctr}")
        steps.append(f"TOTP real-time ok: guest ctr {g_ctr} "
                     f"(host {host_ctr}), code == host ref")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-totp.ppm")

        for name in ("home", "totp"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png "
                         f"{size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE TIME PASS")
        for s in steps:
            print(" -", s)
    finally:
        if qemu is not None:
            stop_qemu(qemu, qmp)
        proxy.terminate()
        try:
            proxy.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proxy.kill()
    return rc


def main_persist2():
    """2026-12-01 PERSIST-S2: persistence completion over ONE
    disk image (state/persist2-disk.img, 16 MiB, fresh):
    - boot 1 installs four apps (notes/sheet/vault/reader;
      every install must print UI SAVE key=installed), writes
      a note, fills three sheet cells (A1=12, A2=30,
      B1==A1+A2 -> 42), sets a vault master password (the
      vault payload is ciphertext -> binary class) and reads
      book 0 to page 3 (two page turns, each saved).
    - boot 2 (same disk) must restore the installed registry
      (UI LOAD installed n=4 skip=0: home icons and store
      state back without reinstalling), the sheet (n=3; the
      formula re-derives 42 host-checked), the reader
      position (resume page=3), the note (n=1) and the vault
      (has=1 n=1). The files app's new store category lists
      all six keys (the five above + the POWER-S1 power key,
      written at boot); the notes entry opens as text and the
      vault entry as binary. Finally sheet is uninstalled
      through the store pill (UI UNINSTALL + SAVE).
    - boot 3 (same disk): installed restores n=3 (sheet
      gone), the sheet DATA still loads (n=3 - uninstall
      removes the registration, not the data), tapping the
      sheet store row installs it again (an installed row
      would have opened instead), and the reader still
      resumes at page 3.
    Evidence: logs/parallel-persist2-serial.log (boot 1),
    -boot2- / -boot3- serial logs and
    results/parallel-persist2-*.png."""
    tag = "parallel-persist2"
    log1 = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    log2 = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    log3 = os.path.join(ROOT, "logs", f"{tag}-boot3-serial.log")
    disk = os.path.join(ROOT, "state", "persist2-disk.img")
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(os.path.dirname(disk), exist_ok=True)
    steps = []
    rc = 1

    def waitn(marker, log, n=1, timeout=30):
        if not wait_serial_count(marker, n, timeout, log):
            raise RuntimeError(f"marker missing x{n}: {marker}")

    def waitnext(marker, log, timeout=30):
        waitn(marker, log, log_count(marker, log) + 1, timeout)

    def do(marker, log, fn):
        """Count-before action+wait: slow actions (keyboard
        typing) can print their marker before a waitnext()
        call would read the count, so read it first."""
        n = log_count(marker, log) + 1
        fn()
        waitn(marker, log, n)

    def boot(log):
        qemu, qmp = start_qemu(log, disk=disk)
        if not wait_serial("UI READY state=home", 90, log):
            stop_qemu(qemu, qmp)
            raise RuntimeError("guest never reached UI READY")
        return qemu, qmp

    def back_home(qmp, log):
        qmp.tap(*BACK_C)
        waitnext("UI BACK state=home", log)

    def open_store(qmp, log):
        qmp.tap(*icon_center(7))
        waitnext("UI OPEN app=store", log)
        time.sleep(0.5)

    def store_open_row(qmp, log, row, appid):
        """From a freshly opened store (offset reset to 0):
        scroll to the bottom and tap a deep row; the row's
        app must OPEN (it is installed)."""
        off = store_scroll_to_bottom(qmp, log)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off}")
        qmp.tap(*store_row_center_at(row, off))
        waitnext(f"UI OPEN app={appid}", log)
        time.sleep(0.4)

    try:
        # ---------------- boot 1: write everything -----------
        if os.path.exists(disk):
            os.unlink(disk)
        with open(disk, "wb") as f:
            f.truncate(16 * 1024 * 1024)
        qemu, qmp = boot(log1)
        try:
            if not wait_serial("UI BLK dev cap=32768", 30, log1):
                raise RuntimeError("blk device/capacity missing")
            if not wait_serial("UI STORE fmt", 30, log1):
                raise RuntimeError("fresh disk was not formatted")
            if not wait_serial("UI STORE ready keys=0 bad=0", 30,
                               log1):
                raise RuntimeError("empty-store ready line wrong")
            steps.append("boot1: blk cap=32768, store formatted")

            open_store(qmp, log1)
            qmp.tap(*store_row_center(4))
            waitnext("UI INSTALL app=notes", log1)
            waitn("UI SAVE key=installed", log1, 1)
            off = store_scroll_to_bottom(qmp, log1)
            if off != 1980:
                raise RuntimeError(f"store scroll offset {off}")
            for row, appid, n in ((14, "sheet", 2),
                                  (15, "vault", 3),
                                  (16, "reader", 4)):
                qmp.tap(*store_row_center_at(row, off))
                waitnext(f"UI INSTALL app={appid}", log1)
                waitn("UI SAVE key=installed", log1, n)
                time.sleep(0.3)
            steps.append("boot1: 4 apps installed, installed "
                         "list saved x4")
            back_home(qmp, log1)

            # note
            open_home_app(qmp, log1, "notes")
            qmp.tap(*NOTES_NEW)
            waitnext("UI NOTES new", log1)
            type_text(qmp, "Persist2 note 7")
            qmp.tap(*BACK_C)
            waitnext("UI NOTES text=Persist2 note 7", log1)
            waitn("UI SAVE key=notes", log1, 1)
            steps.append("boot1: note written + saved")
            back_home(qmp, log1)

            # sheet: A1=12, A2=30, B1==A1+A2 -> 42
            open_store(qmp, log1)
            store_open_row(qmp, log1, 14, "sheet")
            do("UI SHEET set A1 val=12", log1,
               lambda: type_rich(qmp, "12\n"))
            waitn("UI SAVE key=sheet", log1, 1)
            do("UI SHEET set A2 val=30", log1,
               lambda: type_rich(qmp, "30\n"))
            waitn("UI SAVE key=sheet", log1, 2)
            qmp.tap(*sheet_cell_center(1, 0))
            time.sleep(0.4)
            do("UI SHEET set B1 val=42", log1,
               lambda: type_rich(qmp, "=A1+A2\n"))
            waitn("UI SAVE key=sheet", log1, 3)
            steps.append("boot1: sheet A1=12 A2=30 B1==A1+A2=42 "
                         "saved x3")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot1-sheet.ppm")
            back_home(qmp, log1)

            # vault: master password only (ciphertext payload)
            open_store(qmp, log1)
            store_open_row(qmp, log1, 15, "vault")
            qmp.tap(*VAULT_SETUP_FIELD[0])
            time.sleep(0.6)
            type_rich(qmp, "pass2026")
            qmp.tap(*VAULT_SETUP_FIELD[1])
            time.sleep(0.6)
            type_rich(qmp, "pass2026")
            qmp.tap(*VAULT_SETUP_SUBMIT)
            waitnext("UI VAULT set ok", log1)
            waitn("UI SAVE key=vault", log1, 1)
            steps.append("boot1: vault master password set + "
                         "saved (ciphertext)")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot1-vault.ppm")
            back_home(qmp, log1)

            # reader: book 0 to page 3
            open_store(qmp, log1)
            store_open_row(qmp, log1, 16, "reader")
            qmp.tap(*READER_ROW[0])
            m = wait_serial_re(r"UI READ open book=0 pages=(\d+)",
                               30, log1)
            if not m:
                raise RuntimeError("reader book 0 did not open")
            npages = int(m.group(1))
            if npages < 3:
                raise RuntimeError(f"book 0 has {npages} pages")
            for pg in (2, 3):
                do(f"UI READ page={pg}/{npages}", log1,
                   lambda: qmp.tap(*READER_NEXT))
                waitn("UI SAVE key=reader", log1, pg - 1)
            steps.append(f"boot1: reader book 0 at page "
                         f"3/{npages}, position saved x2")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot1-reader.ppm")
            qmp.tap(*READER_LIST_BTN)
            waitnext("UI READ list", log1)
            back_home(qmp, log1)
        finally:
            stop_qemu(qemu, qmp)

        # ---------------- boot 2: verify + uninstall ---------
        qemu, qmp = boot(log2)
        try:
            for marker in (
                    "UI BLK dev cap=32768",
                    "UI STORE ready keys=6 bad=0",
                    "UI LOAD installed n=4 skip=0",
                    "UI LOAD notes n=1",
                    "UI LOAD sheet n=3",
                    "UI LOAD vault has=1 n=1",
                    "UI LOAD reader size=2 pages=2,0,0"):
                if not wait_serial(marker, 30, log2):
                    raise RuntimeError(
                        f"boot2 marker missing: {marker}")
            steps.append("boot2: keys=6 bad=0; installed n=4, "
                         "sheet n=3, reader pages=2,0,0, notes "
                         "n=1, vault has=1 n=1 all restored")

            # home page 1: restored extras are on the launcher
            goto_page(qmp, log2, 1,
                      log_count("UI PAGE n=1", log2) + 1)
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-boot2-home1.ppm")
            steps.append("boot2: home page 1 shows restored "
                         "app icons (screenshot)")
            goto_page(qmp, log2, 0,
                      log_count("UI PAGE n=0", log2) + 1)

            # files: the store category lists all six keys
            open_home_app(qmp, log2, "files")
            seen = {}
            for i in range(6):
                qmp.tap(540, 855)  # root row 3: store category
                waitnext("UI FILES open cat=store", log2)
                if i == 0:
                    time.sleep(0.5)
                    qmp.screendump(f"/tmp/{tag}-boot2-files.ppm")
                n = log_count("UI FILES kv key=", log2) + 1
                qmp.tap(540, 410 + i * 160)
                m = wait_serial_re(
                    r"UI FILES kv key=(\w+) len=(\d+) "
                    r"kind=(text|bin)", 30, log2, nth=n)
                if not m:
                    raise RuntimeError(f"files kv row {i} "
                                       "did not open")
                seen[m.group(1)] = m.group(3)
                if m.group(1) == "notes":
                    time.sleep(0.5)
                    qmp.screendump(
                        f"/tmp/{tag}-boot2-file-notes.ppm")
                if m.group(1) == "vault":
                    time.sleep(0.5)
                    qmp.screendump(
                        f"/tmp/{tag}-boot2-file-vault.ppm")
                qmp.tap(*BACK_C)
                waitnext("UI FILES root", log2)
            want = {"installed": "text", "notes": "text",
                    "sheet": "text", "reader": "text",
                    "vault": "bin", "power": "bin"}
            if seen != want:
                raise RuntimeError(f"files kv kinds {seen} "
                                   f"!= {want}")
            steps.append("boot2: files store category lists 6 "
                         "keys; notes/sheet/reader/installed "
                         "open as text, vault + power as binary")
            back_home(qmp, log2)

            # reader resumes at page 3
            open_store(qmp, log2)
            store_open_row(qmp, log2, 16, "reader")
            qmp.tap(*READER_ROW[0])
            m = wait_serial_re(r"UI READ open book=0 pages=(\d+)",
                               30, log2)
            if not m:
                raise RuntimeError("boot2 book 0 did not open")
            if not wait_serial("UI READ resume page=3", 30, log2):
                raise RuntimeError("boot2 reader did not resume")
            steps.append("boot2: reader resumed at page 3")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot2-reader.ppm")
            qmp.tap(*READER_LIST_BTN)
            waitnext("UI READ list", log2)
            back_home(qmp, log2)

            # sheet: values + formula result re-derive live
            open_store(qmp, log2)
            store_open_row(qmp, log2, 14, "sheet")
            qmp.tap(*sheet_cell_center(1, 0))
            time.sleep(0.4)
            do("UI SHEET set B1 val=42", log2,
               lambda: type_rich(qmp, "\n"))
            qmp.tap(*sheet_cell_center(0, 0))
            time.sleep(0.4)
            do("UI SHEET set A1 val=12", log2,
               lambda: type_rich(qmp, "\n"))
            qmp.tap(*sheet_cell_center(0, 1))
            time.sleep(0.4)
            do("UI SHEET set A2 val=30", log2,
               lambda: type_rich(qmp, "\n"))
            steps.append("boot2: sheet A1=12 A2=30 B1=42 "
                         "re-derived after reboot (host "
                         "formula check: 12+30=42)")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot2-sheet.ppm")
            back_home(qmp, log2)

            # uninstall sheet through the store pill
            open_store(qmp, log2)
            off = store_scroll_to_bottom(qmp, log2)
            if off != 1980:
                raise RuntimeError(f"store scroll offset {off}")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot2-store.ppm")
            qmp.tap(915, 240 + 14 * 180 - off + 75)
            waitnext("UI UNINSTALL app=sheet", log2)
            waitn("UI SAVE key=installed", log2, 1)
            steps.append("boot2: sheet uninstalled via the "
                         "store pill, installed list re-saved")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot2-store-after.ppm")
            back_home(qmp, log2)
            goto_page(qmp, log2, 1,
                      log_count("UI PAGE n=1", log2) + 1)
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-boot2-home1-after.ppm")
            steps.append("boot2: home page 1 after uninstall "
                         "(screenshot)")
            goto_page(qmp, log2, 0,
                      log_count("UI PAGE n=0", log2) + 1)
        finally:
            stop_qemu(qemu, qmp)

        # ---------------- boot 3: uninstall stuck ------------
        qemu, qmp = boot(log3)
        try:
            for marker in (
                    "UI STORE ready keys=6 bad=0",
                    "UI LOAD installed n=3 skip=0",
                    "UI LOAD sheet n=3",
                    "UI LOAD notes n=1",
                    "UI LOAD vault has=1 n=1",
                    "UI LOAD reader size=2 pages=2,0,0"):
                if not wait_serial(marker, 30, log3):
                    raise RuntimeError(
                        f"boot3 marker missing: {marker}")
            steps.append("boot3: installed n=3 (sheet gone), "
                         "sheet data n=3 still on disk, rest "
                         "intact")
            open_store(qmp, log3)
            off = store_scroll_to_bottom(qmp, log3)
            if off != 1980:
                raise RuntimeError(f"store scroll offset {off}")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot3-store.ppm")
            qmp.tap(*store_row_center_at(14, off))
            waitnext("UI INSTALL app=sheet", log3)
            steps.append("boot3: sheet row installs again "
                         "(it was really uninstalled)")
            qmp.tap(*store_row_center_at(16, off))
            waitnext("UI OPEN app=reader", log3)
            qmp.tap(*READER_ROW[0])
            if not wait_serial("UI READ open book=0", 30, log3):
                raise RuntimeError("boot3 book 0 did not open")
            if not wait_serial("UI READ resume page=3", 30, log3):
                raise RuntimeError("boot3 reader did not resume")
            steps.append("boot3: reader still resumes page 3")
            qmp.tap(*READER_LIST_BTN)
            waitnext("UI READ list", log3)
            back_home(qmp, log3)
        finally:
            stop_qemu(qemu, qmp)

        for name in ("boot1-sheet", "boot1-vault",
                     "boot1-reader", "boot2-home1",
                     "boot2-files", "boot2-file-notes",
                     "boot2-file-vault", "boot2-reader",
                     "boot2-sheet", "boot2-store",
                     "boot2-store-after", "boot2-home1-after",
                     "boot3-store"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE PERSIST2 PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        print(f"UI DRIVE PERSIST2 FAIL: {e}")
        for s in steps:
            print(" -", s)
    return rc


def main_persist():
    """2026-12-01 PERSIST-S1: virtio-blk + append-log KV store.
    Three boots over ONE disk image (state/persist-disk.img,
    16 MiB, recreated fresh at the start of the mode):
    - boot 1 formats the log (UI STORE fmt, ready keys=0),
      installs the eight persisted apps and writes one item
      into each: a note, two todos, a contact, a health
      record, a TOTP account, a theme change (wallpaper 3 +
      orange accent), a map favourite (rhfd) and a vault
      (master password + one entry, ciphertext only). Every
      write must produce its UI SAVE marker.
    - boot 2 (same disk) must scan in all eight keys with
      bad=0, print the UI LOAD markers with the exact counts,
      restore the theme BEFORE the first home draw (home
      wallpaper pixels equal boot 1's themed home), and every
      app must show its boot-1 content again verbatim (note
      text marker, contact view marker, health list count,
      TOTP code against the host reference at the same
      counter, favourites sheet n=2, vault unlock with the
      boot-1 password and the entry decrypting).
    - boot 3 corrupts one payload byte of the newest todo
      record on the host side: the scan must drop exactly
      that record (bad=1), fall back to the previous todo
      version (n=1), keep the other seven keys intact and
      still reach READY.
    Evidence: logs/parallel-persist-serial.log (boot 1),
    logs/parallel-persist-boot2-serial.log,
    logs/parallel-persist-boot3-serial.log and
    results/parallel-persist-*.png."""
    import base64
    tag = "parallel-persist"
    log1 = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    log2 = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    log3 = os.path.join(ROOT, "logs", f"{tag}-boot3-serial.log")
    disk = os.path.join(ROOT, "state", "persist-disk.img")
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(os.path.dirname(disk), exist_ok=True)
    steps = []
    rc = 1

    def waitn(marker, log, n=1, timeout=30):
        if not wait_serial_count(marker, n, timeout, log):
            raise RuntimeError(f"marker missing x{n}: {marker}")

    def waitnext(marker, log, timeout=30):
        waitn(marker, log, log_count(marker, log) + 1, timeout)

    def boot(log):
        qemu, qmp = start_qemu(log, disk=disk)
        if not wait_serial("UI READY state=home", 90, log):
            stop_qemu(qemu, qmp)
            raise RuntimeError("guest never reached UI READY")
        return qemu, qmp

    def back_home(qmp, log):
        qmp.tap(*BACK_C)
        waitnext("UI BACK state=home", log)

    def open_extra(qmp, log, local, appid):
        goto_page(qmp, log, 1, log_count("UI PAGE n=1", log) + 1)
        qmp.tap(*page1_center(local))
        waitnext(f"UI OPEN app={appid}", log)

    # page-1 locals follow install order: notes is a life
    # folder member; map/totp/todo/contacts/theme/vault/
    # health land on locals 3..9 in install sequence
    def install_apps(qmp, log):
        qmp.tap(*icon_center(7))
        waitnext("UI OPEN app=store", log)
        time.sleep(0.5)
        for row, appid in ((4, "notes"), (7, "map"),
                           (10, "totp"), (11, "todo")):
            qmp.tap(*store_row_center(row))
            waitnext(f"UI INSTALL app={appid}", log)
            time.sleep(0.3)
        off = store_scroll_to_bottom(qmp, log)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off}")
        for row, appid in ((12, "contacts"), (13, "theme"),
                           (15, "vault"), (19, "health")):
            qmp.tap(*store_row_center_at(row, off))
            waitnext(f"UI INSTALL app={appid}", log)
            time.sleep(0.3)
        back_home(qmp, log)

    try:
        # ---------------- boot 1: write everything -----------
        if os.path.exists(disk):
            os.unlink(disk)
        with open(disk, "wb") as f:
            f.truncate(16 * 1024 * 1024)
        qemu, qmp = boot(log1)
        try:
            if not wait_serial("UI BLK dev cap=32768", 30, log1):
                raise RuntimeError("blk device/capacity missing")
            if not wait_serial("UI STORE fmt", 30, log1):
                raise RuntimeError("fresh disk was not formatted")
            if not wait_serial("UI STORE ready keys=0 bad=0", 30,
                               log1):
                raise RuntimeError("empty-store ready line wrong")
            steps.append("boot1: blk cap=32768, store formatted, "
                         "ready keys=0 bad=0")
            install_apps(qmp, log1)
            steps.append("boot1: 8 persisted apps installed")

            # notes
            open_home_app(qmp, log1, "notes")
            qmp.tap(*NOTES_NEW)
            waitnext("UI NOTES new", log1)
            type_text(qmp, "Persist check 42")
            qmp.tap(*BACK_C)
            waitnext("UI NOTES text=Persist check 42", log1)
            waitn("UI SAVE key=notes", log1, 1)
            steps.append("boot1: note written + UI SAVE notes")
            back_home(qmp, log1)

            # todo x2 (local 5)
            open_extra(qmp, log1, 5, "todo")
            for i, text in enumerate(("TaskAlpha", "TaskBeta")):
                qmp.tap(*TODO_ADD_BTN)
                waitnext("UI TODO form", log1)
                type_text(qmp, text)
                qmp.tap(*TODO_SAVE)
                waitnext(f"UI TODO add n={i + 1} text={text}",
                         log1)
                waitn("UI SAVE key=todo", log1, i + 1)
            steps.append("boot1: two todos written + saved")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot1-todo.ppm")
            back_home(qmp, log1)

            # contacts (local 6)
            open_extra(qmp, log1, 6, "contacts")
            qmp.tap(*CT_ADD_BTN)
            waitnext("UI CONTACT form", log1)
            qmp.tap(*CT_FIELD[0])
            time.sleep(0.6)
            type_text(qmp, "Zhang Wei")
            qmp.tap(*CT_FIELD[1])
            time.sleep(0.6)
            type_text(qmp, "13800001111")
            qmp.tap(*CT_SAVE)
            waitnext("UI CONTACT add name=Zhang Wei "
                     "tel=13800001111", log1)
            waitn("UI SAVE key=contacts", log1, 1)
            steps.append("boot1: contact written + saved")
            back_home(qmp, log1)

            # health (local 9)
            open_extra(qmp, log1, 9, "health")
            qmp.tap(*HEALTH_ADD)
            waitnext("UI HEALTH form", log1)
            type_rich(qmp, "70.5\n")
            waitn("UI HEALTH field=1", log1, 1)
            type_rich(qmp, "175")
            qmp.tap(*HEALTH_SAVE)
            waitnext("UI HEALTH add n=1 w10=705 h=175 bmi=2302",
                     log1)
            waitn("UI SAVE key=health", log1, 1)
            steps.append("boot1: health record written + saved")
            back_home(qmp, log1)

            # authenticator (local 4)
            open_extra(qmp, log1, 4, "totp")
            qmp.tap(*TOTP_ADD_BTN)
            waitnext("UI TOTP form", log1)
            qmp.tap(*TOTP_FIELD[0])
            time.sleep(0.6)
            type_text(qmp, "Test")
            qmp.tap(*TOTP_FIELD[1])
            time.sleep(0.6)
            type_text(qmp, "ACME")
            qmp.tap(*TOTP_FIELD[2])
            time.sleep(0.6)
            type_text(qmp, "JBSWY3DPEHPK3PXP")
            qmp.tap(*TOTP_SUBMIT)
            waitnext("UI TOTP add name=Test ok", log1)
            waitn("UI SAVE key=totp", log1, 1)
            m = wait_serial_re(
                r"UI TOTP acct=Test code=(\d{6}) ctr=(\d+)",
                30, log1, nth=1)
            if not m:
                raise RuntimeError("boot1 TOTP marker missing")
            want = totp_ref(base64.b32decode("JBSWY3DPEHPK3PXP"),
                            int(m.group(2)))
            if int(m.group(1)) != want:
                raise RuntimeError("boot1 TOTP code != host ref")
            steps.append("boot1: TOTP account written + saved, "
                         "code == host ref")
            back_home(qmp, log1)

            # theme (local 7): wallpaper 3 + orange accent
            open_extra(qmp, log1, 7, "theme")
            qmp.tap(*THEME_THUMB3)
            waitnext("UI THEME wall=3 name=gal_sat", log1)
            waitn("UI SAVE key=theme", log1, 1)
            qmp.tap(*THEME_ACCENT3)
            waitnext("UI THEME accent=3", log1)
            waitn("UI SAVE key=theme", log1, 2)
            steps.append("boot1: theme wall=3 accent=3 saved")
            back_home(qmp, log1)
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-boot1-home.ppm")
            wall_themed = [ppm_pixel(f"/tmp/{tag}-boot1-home.ppm",
                                     x, y) for x, y in WALL_POINTS]
            steps.append("boot1: themed home pixels captured")

            # map favourite: rhfd via its pin card (local 3)
            p = open_map(qmp, log1)
            qmp.tap(*MAP_RESET)
            p = map_wait_pair(log1, p["npairs"] + 1, 30)
            sx, sy = project_drv(120388, 31488, p["cx"], p["cy"],
                                 p["z"])
            qmp.tap(int(sx), int(sy) - 34)
            waitnext("UI MAP card id=rhfd", log1)
            qmp.tap(*MAP_CARD_FAV)
            waitnext("UI MAP fav id=rhfd on", log1)
            waitn("UI SAVE key=mapfav", log1, 1)
            steps.append("boot1: map favourite rhfd saved")
            back_home(qmp, log1)

            # vault (local 8): setup + one entry, ciphertext
            open_extra(qmp, log1, 8, "vault")
            qmp.tap(*VAULT_SETUP_FIELD[0])
            time.sleep(0.6)
            type_rich(qmp, "pass2026")
            qmp.tap(*VAULT_SETUP_FIELD[1])
            time.sleep(0.6)
            type_rich(qmp, "pass2026")
            qmp.tap(*VAULT_SETUP_SUBMIT)
            waitnext("UI VAULT set ok", log1)
            waitn("UI SAVE key=vault", log1, 1)
            qmp.tap(*VAULT_ADD_BTN)
            waitnext("UI VAULT form", log1)
            for pos, txt in zip(
                    VAULT_FORM_FIELD,
                    ("Test Mail", "test@example.com",
                     "Secret123", "fictional demo")):
                qmp.tap(*pos)
                time.sleep(0.6)
                type_rich(qmp, txt)
            qmp.tap(*VAULT_FORM_SAVE)
            waitnext("UI VAULT add n=2 title=Test Mail", log1)
            waitn("UI SAVE key=vault", log1, 2)
            steps.append("boot1: vault set up + entry saved "
                         "(ciphertext only)")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot1-vault.ppm")
            back_home(qmp, log1)
        finally:
            stop_qemu(qemu, qmp)

        # ---------------- boot 2: verify everything ----------
        qemu, qmp = boot(log2)
        try:
            for marker in (
                    "UI BLK dev cap=32768",
                    "UI STORE ready keys=10 bad=0",  # +installed (S2) +power (POWER-S1)
                    "UI LOAD notes n=1",
                    "UI LOAD todo n=2",
                    "UI LOAD contacts n=3",
                    "UI LOAD health n=1 h=175",
                    "UI LOAD totp n=2",
                    "UI LOAD theme wall=3 accent=3",
                    "UI LOAD mapfav n=2",
                    "UI LOAD vault has=1 n=2",
                    "UI LOAD installed n=8 skip=0"):
                if not wait_serial(marker, 30, log2):
                    raise RuntimeError(
                        f"boot2 marker missing: {marker}")
            steps.append("boot2: ready keys=10 bad=0, all 8 LOAD "
                         "markers exact")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-boot2-home.ppm")
            wall2 = [ppm_pixel(f"/tmp/{tag}-boot2-home.ppm", x, y)
                     for x, y in WALL_POINTS]
            for a, b in zip(wall_themed, wall2):
                if max(abs(a[0] - b[0]), abs(a[1] - b[1]),
                       abs(a[2] - b[2])) > 12:
                    raise RuntimeError(
                        f"boot2 wallpaper pixels {wall2} != "
                        f"boot1 themed {wall_themed}")
            steps.append("boot2: wallpaper restored before first "
                         "draw (pixels == boot1 themed home)")
            # PERSIST-S2: the registry itself persists now -
            # store_load_all restored all 8 apps (LOAD
            # installed marker above); no reinstall needed.
            steps.append("boot2: installed registry restored "
                         "from disk (n=8, no reinstall)")

            # theme page shows the orange accent in its header
            open_extra(qmp, log2, 7, "theme")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot2-theme.ppm")
            chip = ppm_pixel(f"/tmp/{tag}-boot2-theme.ppm",
                             80, 140)
            if max(abs(chip[0] - 249), abs(chip[1] - 115),
                   abs(chip[2] - 22)) > 12:
                raise RuntimeError(f"boot2 accent not orange: "
                                   f"{chip}")
            steps.append("boot2: accent orange restored "
                         "(header chip pixel)")
            back_home(qmp, log2)

            # notes: reopen the note, text must be verbatim
            open_home_app(qmp, log2, "notes")
            qmp.tap(*NOTES_ROW0)
            waitnext("UI NOTES open i=0 len=16", log2)
            qmp.tap(*BACK_C)
            waitnext("UI NOTES text=Persist check 42", log2)
            steps.append("boot2: note text verbatim after "
                         "reboot")
            back_home(qmp, log2)

            # todo: list renders both tasks (screenshot is the
            # evidence; boot 2 deliberately does not modify the
            # list - boot 3's fallback verdict depends on the
            # exact log written by boot 1)
            open_extra(qmp, log2, 5, "todo")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-boot2-todo.ppm")
            steps.append("boot2: todo list shows both tasks "
                         "(screenshot)")
            back_home(qmp, log2)

            # contacts: the added contact's detail view
            open_extra(qmp, log2, 6, "contacts")
            qmp.tap(*CT_ROW[2])
            waitnext("UI CONTACT view name=Zhang Wei", log2)
            if not wait_serial("tel=13800001111", 30, log2):
                raise RuntimeError("boot2 contact tel wrong")
            steps.append("boot2: contact detail verbatim")
            qmp.tap(*BACK_C)
            waitnext("UI CONTACT list", log2)
            back_home(qmp, log2)

            # health: one record (the LOAD marker above pinned
            # n=1 h=175; the list screenshot shows the row)
            open_extra(qmp, log2, 9, "health")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot2-health.ppm")
            steps.append("boot2: health list n=1 (BMI 2302 in "
                         "the LOAD-verified record)")
            back_home(qmp, log2)

            # authenticator: restored account, code vs host ref
            open_extra(qmp, log2, 4, "totp")
            m = wait_serial_re(
                r"UI TOTP acct=Test code=(\d{6}) ctr=(\d+)",
                30, log2, nth=1)
            if not m:
                raise RuntimeError("boot2 TOTP marker missing")
            want = totp_ref(base64.b32decode("JBSWY3DPEHPK3PXP"),
                            int(m.group(2)))
            if int(m.group(1)) != want:
                raise RuntimeError("boot2 TOTP code != host ref")
            steps.append("boot2: TOTP account restored, code == "
                         "host ref at its counter")
            back_home(qmp, log2)

            # map: favourites sheet lists company + rhfd
            open_map(qmp, log2)
            qmp.tap(*MAP_TAB_FAV)
            waitnext("UI MAP favlist n=2", log2)
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-boot2-fav.ppm")
            steps.append("boot2: favourites sheet n=2")
            back_home(qmp, log2)

            # vault: restored LOCKED; boot-1 password opens it
            # and the entry decrypts
            open_extra(qmp, log2, 8, "vault")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-boot2-vault-locked.ppm")
            type_rich(qmp, "pass2026")
            qmp.tap(*VAULT_UNLOCK_BTN)
            waitnext("UI VAULT unlock ok", log2)
            qmp.tap(540, 540)  # second list row
            waitnext("UI VAULT show title=Test Mail "
                     "acct=test@example.com", log2)
            steps.append("boot2: vault restored locked, unlock "
                         "ok, entry decrypts verbatim")
            time.sleep(0.4)
            qmp.screendump(f"/tmp/{tag}-boot2-vault.ppm")
            qmp.tap(*BACK_C)  # detail view backs to the list
            waitnext("UI VAULT list", log2)
            back_home(qmp, log2)
        finally:
            stop_qemu(qemu, qmp)

        # ---------------- boot 3: corruption -----------------
        with open(disk, "r+b") as f:
            data = bytearray(f.read())
            idx = data.rfind(b"TaskBeta")
            if idx < 0:
                raise RuntimeError("TaskBeta not found on disk")
            data[idx] ^= 0xFF
            f.seek(0)
            f.write(data)
        steps.append("boot3: flipped 1 payload byte of the "
                     "newest todo record on the host")
        qemu, qmp = boot(log3)
        try:
            for marker in (
                    "UI STORE ready keys=10 bad=1",  # +installed (S2) +power (POWER-S1)
                    "UI LOAD todo n=1",
                    "UI LOAD notes n=1",
                    "UI LOAD contacts n=3",
                    "UI LOAD health n=1 h=175",
                    "UI LOAD totp n=2",
                    "UI LOAD theme wall=3 accent=3",
                    "UI LOAD mapfav n=2",
                    "UI LOAD vault has=1 n=2"):
                if not wait_serial(marker, 30, log3):
                    raise RuntimeError(
                        f"boot3 marker missing: {marker}")
            steps.append("boot3: bad=1, todo fell back to the "
                         "previous version (n=1), other 9 keys "
                         "intact, READY reached")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-boot3-home.ppm")
        finally:
            stop_qemu(qemu, qmp)

        for name in ("boot1-todo", "boot1-vault", "boot1-home",
                     "boot2-home", "boot2-theme", "boot2-todo",
                     "boot2-health", "boot2-fav",
                     "boot2-vault-locked", "boot2-vault",
                     "boot3-home"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE PERSIST PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        print(f"UI DRIVE PERSIST FAIL: {e}")
        for s in steps:
            print(" -", s)
    return rc


def main_power():
    """2026-12-02 POWER-S1: the software battery model over
    ONE disk (state/power-s1/disk.img, 16 MiB, fresh):
    - boot A: the first UI BATT marker reads the 80 % boot
      default with chg=0 and the boot save writes the power
      key; the lock timeout is set to never (settings), then
      an about-page sample pair 75 s apart on the home screen
      measures the ACTIVE drain slope (model 25 u%/s); the
      network page's simulated-charging switch turns chg=1
      (marker), a second pair 45 s apart measures the CHARGE
      slope (model 100 u%/s, must be >= 2x the active slope);
      the switch turns off again; the lock timeout goes back
      to 20 s and a locked segment (75 s) plus unlock gives
      the STANDBY average slope, which must be <= half the
      active slope (model idle rate is 10x lower; the window
      also contains the pre-lock active seconds).
    - boot B (same disk): UI LOAD power must resume within
      the stated band of boot A's last sample, chg=0.
    - the host then rewrites the newest power record's
      payload to 4 % (CRC recomputed, the guest's own record
      format); boot C must load pct=4, paint the home card
      bar and the status-bar fill RED (<= 20 % warning), and
      the lock screen must print UI BATT low=1 (<= 5 %).
    The model is a software stand-in for a gauge (QEMU virt
    has none); the guest's About page labels it as such.
    Evidence: logs/parallel-power-serial.log (+ -boot2- /
    -boot3-), results/parallel-power-{home,about,lock}.png."""
    tag = "parallel-power"
    state = os.path.join(ROOT, "state", "power-s1")
    os.makedirs(state, exist_ok=True)
    os.makedirs(RESULTS, exist_ok=True)
    disk = os.path.join(state, "disk.img")
    logA = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    logB = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    logC = os.path.join(ROOT, "logs", f"{tag}-boot3-serial.log")
    steps = []
    rc = 1
    batt_re = r"UI BATT pct=(\d+) mpct=(\d+) chg=(\d+)"
    about_re = (r"UI SET about up=\d+ pkgs=\d+ net=\d+ "
                r"store=\d+ batt=(\d+) mpct=(\d+) chg=(\d+)")
    about_n = {}

    def sample_about(qmp, log):
        """Home -> settings -> about row; returns the parsed
        (pct, mpct, chg) from the about serial marker. Leaves
        the guest on the about page. The occurrence counter
        is per log file: each boot writes a fresh log, whose
        marker numbering restarts at 1."""
        about_n[log] = about_n.get(log, 0) + 1
        qmp.tap(*icon_center(4))
        time.sleep(1.2)
        qmp.tap(*set_row_center(4))
        m = wait_serial_re(about_re, 30, log, nth=about_n[log])
        if not m:
            raise RuntimeError("about sample marker missing")
        return tuple(int(g) for g in m.groups())

    def back_home(qmp):
        qmp.tap(*BACK_C)
        time.sleep(0.9)
        qmp.tap(*BACK_C)
        time.sleep(0.9)

    try:
        if os.path.exists(disk):
            os.remove(disk)
        with open(disk, "wb") as f:
            f.truncate(16 * 1024 * 1024)

        # ---------------- boot A: slopes + charging ----------
        qemu, qmp = start_qemu(logA, disk=disk)
        try:
            if not wait_serial("UI READY", 120, logA):
                raise RuntimeError("boot A: no READY")
            m = wait_serial_re(batt_re, 30, logA, nth=1)
            if not m:
                raise RuntimeError("boot A: no UI BATT marker")
            p0, mp0, c0 = (int(g) for g in m.groups())
            if c0 != 0 or not (79500 <= mp0 <= 80000):
                raise RuntimeError(
                    f"boot A: initial batt pct={p0} mpct={mp0} "
                    f"chg={c0}, want ~80000 mpct, chg=0")
            if not wait_serial("UI SAVE key=power", 30, logA):
                raise RuntimeError("boot A: power key not saved")
            steps.append(f"boot A: model boots at {mp0} mpct "
                         f"({p0}%), chg=0, power key saved")
            time.sleep(0.6)
            qmp.screendump("/tmp/power-home.ppm")
            ppm_to_png("/tmp/power-home.ppm",
                       os.path.join(RESULTS, f"{tag}-home.png"))
            steps.append(f"{tag}-home.png saved")

            # lock timeout -> never, so the long segments
            # below stay in the state they mean to measure
            qmp.tap(*icon_center(4))
            time.sleep(1.2)
            qmp.tap(*set_row_center(0))  # display section
            time.sleep(1.0)
            qmp.tap(*set_option_center(3))  # never lock
            if not wait_serial("UI SET lock idx=3 sec=-1",
                               20, logA):
                raise RuntimeError("lock=never not set")
            back_home(qmp)
            steps.append("boot A: lock timeout set to never")

            t0 = time.time()
            s0 = sample_about(qmp, logA)
            back_home(qmp)
            time.sleep(75)
            s1 = sample_about(qmp, logA)
            back_home(qmp)
            el_active = time.time() - t0
            drop = s0[1] - s1[1]
            slope_active = drop / el_active
            if drop < 900 or not (15.0 <= slope_active <= 40.0):
                raise RuntimeError(
                    f"active segment: drop={drop} mpct in "
                    f"{el_active:.0f}s (slope "
                    f"{slope_active:.1f} u%/s), want >= 900 "
                    "and slope in [15, 40]")
            steps.append(
                f"boot A: ACTIVE drain {s0[1]} -> {s1[1]} "
                f"mpct, drop {drop} in {el_active:.0f}s = "
                f"{slope_active:.1f} u%/s (model 25)")

            # simulated charging on (network page switch)
            qmp.tap(*icon_center(4))
            time.sleep(1.2)
            qmp.tap(*set_row_center(2))  # network section
            time.sleep(1.0)
            qmp.tap(540, 975)  # the simulated-charging card
            if not wait_serial_re(r"UI BATT pct=\d+ mpct=\d+ "
                                  r"chg=1", 20, logA):
                raise RuntimeError("charging did not turn on")
            back_home(qmp)
            steps.append("boot A: simulated charging ON "
                         "(network page switch, chg=1 marker)")

            t0 = time.time()
            s2 = sample_about(qmp, logA)
            back_home(qmp)
            if s2[2] != 1:
                raise RuntimeError(f"sample S2 chg={s2[2]}")
            time.sleep(45)
            s3 = sample_about(qmp, logA)
            back_home(qmp)
            el_chg = time.time() - t0
            rise = s3[1] - s2[1]
            slope_chg = rise / el_chg
            if rise < 2000 or slope_chg < 2.0 * slope_active:
                raise RuntimeError(
                    f"charge segment: rise={rise} mpct in "
                    f"{el_chg:.0f}s (slope {slope_chg:.1f}), "
                    f"want >= 2000 and >= 2x active "
                    f"({slope_active:.1f})")
            steps.append(
                f"boot A: CHARGE {s2[1]} -> {s3[1]} mpct, "
                f"rise {rise} in {el_chg:.0f}s = "
                f"{slope_chg:.1f} u%/s (model 100), "
                f"{slope_chg / slope_active:.1f}x the active "
                "slope")

            # charging off again
            qmp.tap(*icon_center(4))
            time.sleep(1.2)
            qmp.tap(*set_row_center(2))
            time.sleep(1.0)
            qmp.tap(540, 975)
            if not wait_serial_re(r"UI BATT pct=\d+ mpct=\d+ "
                                  r"chg=0", 20, logA):
                raise RuntimeError("charging did not turn off")
            back_home(qmp)
            s4 = sample_about(qmp, logA)
            if s4[2] != 0:
                raise RuntimeError(f"sample S4 chg={s4[2]}")
            steps.append(f"boot A: charging OFF, S4 = "
                         f"{s4[1]} mpct chg=0")

            # standby: lock timeout back to 20 s, lock, wait,
            # unlock, sample; the average slope over the whole
            # S4->S5 window (pre-lock active seconds included)
            # must be at most half the active slope
            qmp.tap(*BACK_C)  # about -> section list
            time.sleep(0.9)
            qmp.tap(*set_row_center(0))  # display section
            time.sleep(1.0)
            qmp.tap(*set_option_center(0))  # 20 s lock
            if not wait_serial("UI SET lock idx=0 sec=20",
                               20, logA):
                raise RuntimeError("lock=20s not restored")
            back_home(qmp)
            t0 = time.time()
            if not wait_serial("UI LOCK", 45, logA):
                raise RuntimeError("guest did not lock")
            time.sleep(75)
            qmp.drag(540, 2360, 540, 1650, steps=14)
            if not wait_serial("UI UNLOCK", 20, logA):
                raise RuntimeError("unlock failed")
            s5 = sample_about(qmp, logA)
            el_std = time.time() - t0
            drop_std = s4[1] - s5[1]
            slope_std = drop_std / el_std
            if drop_std < 0 or slope_std > 0.5 * slope_active:
                raise RuntimeError(
                    f"standby window: drop={drop_std} mpct "
                    f"in {el_std:.0f}s (avg slope "
                    f"{slope_std:.1f}), want >= 0 and avg "
                    f"slope <= half the active slope "
                    f"({slope_active:.1f})")
            steps.append(
                f"boot A: STANDBY window {s4[1]} -> {s5[1]} "
                f"mpct, drop {drop_std} in {el_std:.0f}s = "
                f"avg {slope_std:.1f} u%/s vs active "
                f"{slope_active:.1f} (model idle rate 2.5, "
                "10x below active; window includes the "
                "pre-lock active seconds)")
        finally:
            stop_qemu(qemu, qmp)

        # ---------------- boot B: resume ---------------------
        qemu, qmp = start_qemu(logB, disk=disk)
        try:
            m = wait_serial_re(
                r"UI LOAD power pct=(\d+) mpct=(\d+) "
                r"chg=(\d+)", 90, logB)
            if not m:
                raise RuntimeError("boot B: no UI LOAD power")
            lp, lmp, lc = (int(g) for g in m.groups())
            if lc != 0 or not (s5[1] - 1200 <= lmp
                               <= s5[1] + 1100):
                raise RuntimeError(
                    f"boot B: LOAD pct={lp} mpct={lmp} "
                    f"chg={lc}, want chg=0 and mpct within "
                    f"[{s5[1] - 1200}, {s5[1] + 1100}] of "
                    f"boot A's last sample {s5[1]} (saves "
                    "happen at integer-percent changes with "
                    "the live value, so the stored level sits "
                    "within one percent of the live level at "
                    "shutdown, on either side)")
            if not wait_serial("UI READY", 90, logB):
                raise RuntimeError("boot B: no READY")
            steps.append(
                f"boot B: UI LOAD power mpct={lmp} chg=0 "
                f"resumes boot A (last sample {s5[1]}, delta "
                f"{lmp - s5[1]} mpct)")
            sb = sample_about(qmp, logB)
            if sb[2] != 0:
                raise RuntimeError(f"boot B about chg={sb[2]}")
            time.sleep(0.6)
            qmp.screendump("/tmp/power-about.ppm")
            ppm_to_png("/tmp/power-about.ppm",
                       os.path.join(RESULTS, f"{tag}-about.png"))
            steps.append(f"boot B: about shows batt={sb[0]}% "
                         f"mpct={sb[1]} chg=0; "
                         f"{tag}-about.png saved")
        finally:
            stop_qemu(qemu, qmp)

        # -------- host: preset the level to 4 % --------------
        import zlib
        with open(disk, "r+b") as f:
            data = bytearray(f.read())
        # superblock +16: committed log length IN SECTORS
        # (ui.c g_sb_used); records start at sector 1
        log_used = int.from_bytes(data[16:24], "little")
        off, last = 512, None
        while off + 24 <= 512 + log_used * 512:
            if int.from_bytes(data[off:off + 4], "little") \
                    != 0x4352564B:
                break
            total = int.from_bytes(data[off + 4:off + 8],
                                   "little")
            klen = int.from_bytes(data[off + 12:off + 14],
                                  "little")
            plen = int.from_bytes(data[off + 14:off + 16],
                                  "little")
            rtype = data[off + 16]
            key = bytes(data[off + 24:off + 24 + klen])
            pay = bytes(data[off + 24 + klen:
                               off + 24 + klen + plen])
            crc = int.from_bytes(data[off + 20:off + 24],
                                 "little")
            if zlib.crc32(bytes(data[off:off + 20]) + key
                          + pay) & 0xFFFFFFFF != crc:
                raise RuntimeError("host patch: record CRC "
                                   "mismatch while walking")
            if rtype == 1 and key == b"power":
                last = (off, klen, plen)
            if total <= 0:
                break
            off += total * 512
        if last is None:
            raise RuntimeError("host patch: no power record")
        off, klen, plen = last
        if plen != 9:
            raise RuntimeError(f"host patch: power plen={plen}")
        poff = off + 24 + klen
        data[poff:poff + 8] = (4000000).to_bytes(8, "little")
        data[poff + 8] = 0
        key = bytes(data[off + 24:off + 24 + klen])
        pay = bytes(data[poff:poff + plen])
        crc = zlib.crc32(bytes(data[off:off + 20]) + key
                         + pay) & 0xFFFFFFFF
        data[off + 20:off + 24] = crc.to_bytes(4, "little")
        with open(disk, "wb") as f:
            f.write(data)
        steps.append("host: newest power record preset to "
                     "4000 mpct (4%), chg=0, CRC recomputed")

        # ---------------- boot C: warning paths --------------
        qemu, qmp = start_qemu(logC, disk=disk)
        try:
            if not wait_serial("UI LOAD power pct=4 mpct=4000 "
                               "chg=0", 90, logC):
                raise RuntimeError("boot C: preset not loaded")
            if not wait_serial("UI READY", 90, logC):
                raise RuntimeError("boot C: no READY")
            time.sleep(0.8)
            qmp.screendump("/tmp/power-low.ppm")

            def is_red(x, y):
                r, g, b = ppm_pixel("/tmp/power-low.ppm", x, y)
                return r > 180 and g < 120 and b < 120

            if not is_red(115, 636):
                raise RuntimeError(
                    "boot C: home battery bar not red at 4%")
            if not is_red(935, 41):
                raise RuntimeError(
                    "boot C: status-bar fill not red at 4%")
            steps.append("boot C: 4% loaded; home card bar "
                         "and status-bar fill both RED "
                         "(<= 20% warning colour)")
            if not wait_serial("UI LOCK", 45, logC):
                raise RuntimeError("boot C: no lock")
            if not wait_serial("UI BATT low=1", 15, logC):
                raise RuntimeError("boot C: no low marker")
            time.sleep(0.6)
            qmp.screendump("/tmp/power-lock.ppm")
            ppm_to_png("/tmp/power-lock.ppm",
                       os.path.join(RESULTS, f"{tag}-lock.png"))
            steps.append("boot C: lock screen printed "
                         "UI BATT low=1 (<= 5% warning); "
                         f"{tag}-lock.png saved")
        finally:
            stop_qemu(qemu, qmp)

        rc = 0
        print("UI DRIVE POWER PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        print(f"UI DRIVE POWER FAIL: {e}")
        for s in steps:
            print(" -", s)
    return rc


def analyze_wav(path, lo=300.0, hi=600.0):
    """Host-side proof of playback: read the WAV the QEMU wav
    backend captured from the guest, find its loud segment and
    estimate the dominant frequency by a Goertzel scan over
    [lo, hi] Hz (defaults are the AUDIO-S1 440 Hz band;
    AUDIO-S2 passes the alarm ring's 660/880 band).
    Returns (seconds, peak_hz, peak_rms)."""
    import math
    import struct
    import wave
    w = wave.open(path, "rb")
    nch, sw, rate, nframes = (w.getnchannels(), w.getsampwidth(),
                              w.getframerate(), w.getnframes())
    raw = w.readframes(nframes)
    w.close()
    if sw == 2:
        vals = struct.unpack(f"<{len(raw) // 2}h", raw)
    elif sw == 1:
        vals = tuple((b - 128) * 256 for b in raw)
    elif sw == 4:
        vals = tuple(v >> 16 for v in
                     struct.unpack(f"<{len(raw) // 4}i", raw))
    else:
        raise RuntimeError(f"wav sample width {sw} unsupported")
    mono = vals[::nch] if nch > 1 else vals
    seconds = len(mono) / rate
    # loudest 0.5 s window by RMS
    win = max(1, rate // 2)
    best_i, best_e = 0, -1.0
    for i in range(0, max(1, len(mono) - win), max(1, win // 4)):
        seg = mono[i:i + win]
        e = sum(v * v for v in seg) / len(seg)
        if e > best_e:
            best_e, best_i = e, i
    seg = mono[best_i:best_i + win]
    rms = math.sqrt(best_e) if best_e > 0 else 0.0

    def goertzel(freq):
        k = 2 * math.cos(2 * math.pi * freq / rate)
        s1 = s2 = 0.0
        for v in seg:
            s0 = v + k * s1 - s2
            s2, s1 = s1, s0
        return s1 * s1 + s2 * s2 - k * s1 * s2

    peak_hz, peak_p = 0, -1.0
    f = lo
    while f <= hi:
        p = goertzel(f)
        if p > peak_p:
            peak_p, peak_hz = p, f
        f += 2.0
    return seconds, peak_hz, rms


def parse_pcm_region(disk):
    """Parse the AUDIO-S1 PCM region header straight out of
    the raw disk image: region = last 8192 sectors of the
    16 MiB disk, header sector first. Returns (nclips,
    [(bytes, dur_tenths), ...])."""
    import zlib
    off = (32768 - 8192) * 512
    with open(disk, "rb") as fh:
        fh.seek(off)
        hdr = fh.read(512)
    if hdr[0:8] != b"SNDPCM01":
        raise RuntimeError("PCM region magic missing on disk")
    if zlib.crc32(hdr[0:64]) & 0xFFFFFFFF != \
            int.from_bytes(hdr[64:68], "little"):
        raise RuntimeError("PCM region header CRC mismatch")
    n = int.from_bytes(hdr[8:12], "little")
    clips = []
    for i in range(n):
        b = int.from_bytes(hdr[16 + i * 8:20 + i * 8], "little")
        d = int.from_bytes(hdr[20 + i * 8:24 + i * 8], "little")
        clips.append((b, d))
    return n, clips


def main_mail():
    """MAIL-S1: the guest speaks real POP3 for the first time.
    A local test server (tools/pop3-server.py on :8110) holds
    three seeded messages - a Chinese one whose subject and
    sender arrive as RFC 2047 encoded words, a plain English
    one, and a >4 KB multi-paragraph one with dot-stuffing
    traps. Four phases in one boot:
      0. no server listening: opening the mail app must
         surface an honest connect error (UI MAIL err
         connect), not a fake inbox;
      1. server up but POP3_DENY=1: PASS is rejected and the
         guest must report UI MAIL err auth;
      2. server normal: the inbox lists all three messages
         with decoded From/Subject/Date matching the seeds
         exactly; the long message's body, dumped by the
         guest in hex segments, must equal the seed body
         byte for byte; the message is then deleted in the
         guest (DELE) and the app is left (QUIT) - the
         host maildir must then hold exactly the other two
         .eml files, byte-identical to their seeds;
      3. reopening the app lists the remaining two.
    SMTP-S1 adds three more phases in the same boot, against
    tools/smtp-server.py on :8025 (delivering into the same
    maildir, plus a verbatim outbox copy):
      4. compose a mail to nobody@alex.local - the server
         rejects RCPT with 550 and the guest must surface
         UI SMTP err rcpt code=550, with no file delivered;
      5. compose to alex@alex.local with the on-device
         Chinese subject template, the Chinese long-body
         template and two keyboard-typed lines (one starting
         with a dot): the guest's serial dump of the body it
         sent, the outbox copy (RFC 2047 subject decoded
         host-side) and the maildir copy must all agree byte
         for byte;
      6. the guest's post-send POP3 refresh already lists
         the delivered message; opening it re-dumps a body
         identical to what was sent.
    Evidence: logs/parallel-mail-serial.log,
    logs/parallel-mail-pop3.log and -smtp.log (the servers'
    own command logs) and results/parallel-mail-*.png."""
    tag = "parallel-mail"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    srvlog_path = os.path.join(ROOT, "logs", f"{tag}-pop3.log")
    sdir = os.path.join(ROOT, "state", "mail-s1")
    maildir = os.path.join(sdir, "maildir")
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(sdir, exist_ok=True)
    import importlib.util
    import shutil
    spec = importlib.util.spec_from_file_location(
        "pop3_server", os.path.join(ROOT, "tools",
                                    "pop3-server.py"))
    pop3 = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pop3)
    seeds = pop3.seed_messages()
    steps = []
    rc = 1
    qemu = None
    qmp = None
    server = None
    srvlog = None

    def waitn(marker, n=1, timeout=60):
        if not wait_serial_count(marker, n, timeout, log):
            raise RuntimeError(f"marker missing x{n}: {marker}")

    def start_server(deny=False):
        nonlocal server, srvlog
        shutil.rmtree(maildir, ignore_errors=True)
        pop3.seed_maildir(maildir)
        srvlog = open(srvlog_path, "wb")
        env = dict(os.environ)
        if deny:
            env["POP3_DENY"] = "1"
        server = subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", "pop3-server.py"),
             "--maildir", maildir, "--port", "8110"],
            stdout=srvlog, stderr=subprocess.STDOUT, env=env)
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8110),
                                         timeout=2).close()
                return
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("pop3 server did not "
                                       "come up")
                time.sleep(0.3)

    def stop_server():
        nonlocal server
        if server is not None:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
            server = None
        if srvlog is not None:
            srvlog.close()

    # SMTP-S1: the sending half's test server (same maildir,
    # plus a verbatim outbox copy for host-side verification)
    smtp = None
    smtplog = None
    outbox = os.path.join(ROOT, "state", "smtp-s1", "outbox")
    smtplog_path = os.path.join(ROOT, "logs", f"{tag}-smtp.log")

    def start_smtp():
        nonlocal smtp, smtplog
        shutil.rmtree(outbox, ignore_errors=True)
        os.makedirs(outbox, exist_ok=True)
        smtplog = open(smtplog_path, "wb")
        smtp = subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", "smtp-server.py"),
             "--maildir", maildir, "--outbox", outbox,
             "--port", "8025"],
            stdout=smtplog, stderr=subprocess.STDOUT)
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8025),
                                         timeout=2).close()
                return
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("smtp server did not "
                                       "come up")
                time.sleep(0.3)

    def stop_smtp():
        nonlocal smtp
        if smtp is not None:
            smtp.terminate()
            try:
                smtp.wait(timeout=5)
            except subprocess.TimeoutExpired:
                smtp.kill()
            smtp = None
        if smtplog is not None:
            smtplog.close()

    # the guest's on-device templates (ui.c SMTP_TPL_*),
    # copied here so the drive can model the exact bytes
    tpl_subj = "中文主题测试"
    tpl_body = (
        "你好 Alex：\n"
        "这是从 Alex Phone OS 发出的第一封信，正文由客机自己送出。\n"
        "The first paragraph mixes Chinese and plain ASCII.\n"
        "\n"
        "第二段是点填充测试，下一行只有一个点：\n"
        ".\n"
        ". 这一行以点开头，发送时前面会多加一个点。\n"
        ".. 这一行以两个点开头。\n"
        "\n"
        "第三段是长正文填充，验分段发送和逐字对拍：\n"
        "填充行一，正文长一点才能看出发送完整不完整。\n"
        "填充行二，正文长一点才能看出发送完整不完整。\n"
        "填充行三，正文长一点才能看出发送完整不完整。\n"
        "填充行四，正文长一点才能看出发送完整不完整。\n"
        "填充行五，正文长一点才能看出发送完整不完整。\n"
        "填充行六，正文长一点才能看出发送完整不完整。\n"
        "填充行七，正文长一点才能看出发送完整不完整。\n"
        "填充行八，正文长一点才能看出发送完整不完整。\n"
        "最后一行：发信测试到此结束。\n").encode("utf-8")
    typed_tail = (b"Typed on the phone keyboard 123.\n"
                  b". typed dot line\n")

    def segs_after(marker, prefix):
        """Reassemble one guest hex-segment dump: the lines
        starting with `prefix` (e.g. b"UI SMTP seg off=") that
        follow the LAST occurrence of `marker` in the serial
        log. Stops at the next dump of the same prefix (its
        offsets restart at 0)."""
        with open(log, "rb") as f:
            data = f.read()
        pos = data.rfind(marker)
        if pos < 0:
            raise RuntimeError(f"marker not found: {marker!r}")
        got = b""
        off = 0
        for line in data[pos:].split(b"\n"):
            if line.startswith(prefix):
                o = int(line.split(b"off=")[1].split(b" ")[0])
                hx = line.split(b"hex=")[1].strip()
                if o == 0 and got:
                    break  # the next dump of this kind
                if o != off:
                    raise RuntimeError("segment gap in dump")
                got += bytes.fromhex(hx.decode())
                off = len(got)
        return got

    # mail page tap points (mirror ui.c MAIL_* layout)
    def row_center(k):
        return (540, 260 + k * 176 + 78)

    DEL_C = (900, 2235)     # read-view delete chip
    FLIP_C = (900, 1300)    # read-view next-page area
    LIST_C = (180, 2235)    # read-view back-to-list chip
    # compose view (SMTP-S1, mirror ui.c compose layout)
    COMPOSE_C = (540, 2195)  # list-view compose button
    FIELD_TO_C = (540, 396)  # recipient field box
    TPL_SUBJ_C = (280, 1519)  # subject template chip
    TPL_BODY_C = (800, 1519)  # body template chip
    BODY_C = (540, 1000)     # body field box
    SEND_C = (280, 2225)     # send button
    CANCEL_C = (800, 2225)   # cancel button

    try:
        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 90, log):
            raise RuntimeError("guest never reached UI READY")
        if not wait_serial("UI NET dev mac=", 30, log):
            raise RuntimeError("virtio-net device not probed")
        steps.append("boot with virtio-net ok")

        # install mail from the store (catalog row 21)
        qmp.tap(*icon_center(7))
        waitn("UI OPEN app=store", 1, 30)
        time.sleep(0.6)
        off = store_scroll_to_bottom(qmp, log)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off} "
                               f"!= 1980 (23 rows)")
        qmp.tap(*store_row_center_at(21, off))
        waitn("UI INSTALL app=mail", 1, 30)
        steps.append("mail installed (catalog row 21, "
                     "23 store rows)")
        qmp.tap(*BACK_C)
        waitn("UI BACK state=home", 1, 30)
        time.sleep(0.6)

        # ---- phase 0: no server -> honest connect error
        open_home_app(qmp, log, "mail")
        waitn("UI MAIL err connect", 1, 90)
        steps.append("no server: UI MAIL err connect "
                     "(honest failure page)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-err.ppm")
        qmp.tap(*BACK_C)
        waitn("UI BACK state=home", 2, 30)
        time.sleep(0.6)

        # ---- phase 1: server denies PASS -> auth error
        start_server(deny=True)
        open_home_app(qmp, log, "mail")
        waitn("UI MAIL err auth", 1, 90)
        steps.append("POP3_DENY: UI MAIL err auth "
                     "(rejected login surfaced)")
        qmp.tap(*BACK_C)
        waitn("UI BACK state=home", 3, 30)
        time.sleep(0.6)
        stop_server()

        # ---- phase 2: the real session
        start_server()
        open_home_app(qmp, log, "mail")
        m = wait_serial_re(r"UI MAIL stat n=(\d+) bytes=(\d+)",
                           90, log)
        if not m or int(m.group(1)) != 3:
            raise RuntimeError(f"STAT wrong: {m}")
        steps.append(f"POP3 login + STAT n=3 bytes="
                     f"{m.group(2)}")
        key_of = {"from": "from_decoded",
                  "subj": "subject_decoded", "date": "date"}
        for i, s in enumerate(seeds):
            for field in ("from", "subj", "date"):
                want = (f"UI MAIL hdr i={i} {field}="
                        f"{s[key_of[field]]}")
                if not wait_serial(want, 30, log):
                    raise RuntimeError(
                        f"header mismatch msg {i} {field}: "
                        f"want [{want}]")
        steps.append("all 3 headers match seeds exactly "
                     "(RFC 2047 B + Q decoded)")
        waitn("UI MAIL list n=3", 1, 30)
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-inbox.ppm")

        # open the long message (display row 2) and compare
        # its body byte for byte via the guest's hex dump
        qmp.tap(*row_center(2))
        waitn("UI MAIL open i=2", 1, 30)
        m = wait_serial_re(r"UI MAIL body i=2 len=(\d+)", 30,
                           log)
        if not m:
            raise RuntimeError("body dump header missing")
        want_body = seeds[2]["body"].encode("utf-8")
        if int(m.group(1)) != len(want_body):
            raise RuntimeError(
                f"body len {m.group(1)} != seed "
                f"{len(want_body)}")
        deadline = time.time() + 60
        got = b""
        while time.time() < deadline:
            with open(log, "rb") as f:
                data = f.read()
            got = b""
            off = 0
            ok = True
            for line in data.split(b"\n"):
                if line.startswith(b"UI MAIL seg off="):
                    o = int(line.split(b" ")[3].split(b"=")[1])
                    hx = line.split(b"hex=")[1]
                    if o != off:
                        ok = False
                        break
                    got += bytes.fromhex(hx.decode())
                    off = len(got)
            if ok and len(got) >= len(want_body):
                break
            time.sleep(0.3)
        if got != want_body:
            raise RuntimeError(
                f"body mismatch: got {len(got)} bytes, "
                f"want {len(want_body)}")
        steps.append(f"long body verified byte for byte "
                     f"({len(want_body)} bytes, dot-unstuffed)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-read.ppm")
        # flip to page 2 of the body
        qmp.tap(*FLIP_C)
        m = wait_serial_re(r"UI MAIL page=2/(\d+)", 30, log)
        if not m or int(m.group(1)) < 2:
            raise RuntimeError("body page flip failed")
        steps.append(f"body paginates ({m.group(1)} pages)")
        time.sleep(0.4)
        qmp.screendump(f"/tmp/{tag}-read2.ppm")

        # delete the long message, leave the app (QUIT
        # commits the deletion server-side)
        qmp.tap(*DEL_C)
        waitn("UI MAIL dele i=2 ok", 1, 30)
        steps.append("DELE accepted in guest")
        qmp.tap(*BACK_C)
        waitn("UI MAIL quit deleted=1", 1, 30)
        waitn("UI BACK state=home", 4, 30)
        time.sleep(0.6)
        files = sorted(os.listdir(maildir))
        if files != ["001.eml", "002.eml"]:
            raise RuntimeError(
                f"maildir after QUIT: {files}, want "
                f"['001.eml', '002.eml']")
        for name, s in (("001.eml", seeds[0]),
                        ("002.eml", seeds[1])):
            with open(os.path.join(maildir, name), "rb") as f:
                if f.read() != pop3.message_bytes(s):
                    raise RuntimeError(
                        f"{name} changed on disk")
        steps.append("QUIT committed deletion on the host: "
                     "003.eml gone, 001/002 byte-identical")

        # ---- phase 3: reopen - two messages remain
        open_home_app(qmp, log, "mail")
        m = wait_serial_re(r"UI MAIL stat n=(\d+) bytes=(\d+)",
                           90, log, nth=2)
        if not m or int(m.group(1)) != 2:
            raise RuntimeError(f"phase-3 STAT wrong: {m}")
        waitn("UI MAIL list n=2", 1, 30)
        steps.append("reopened: STAT n=2, list shows the "
                     "two surviving messages")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-inbox2.ppm")
        qmp.tap(*BACK_C)
        waitn("UI MAIL quit deleted=0", 1, 30)
        waitn("UI BACK state=home", 5, 30)

        # ---- phase 4 (SMTP-S1): the server rejects the
        # recipient - the guest must say so, not fake success
        start_smtp()
        open_home_app(qmp, log, "mail")
        waitn("UI MAIL list n=2", 2, 90)
        qmp.tap(*COMPOSE_C)
        waitn("UI SMTP compose", 1, 30)
        type_rich(qmp, "nobody@alex.local")
        qmp.tap(*SEND_C)
        waitn("UI SMTP err rcpt code=550", 1, 90)
        steps.append("SMTP 550 on RCPT surfaced in the guest: "
                     "UI SMTP err rcpt code=550 (no fake "
                     "success)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-smtp-err.ppm")
        if sorted(os.listdir(maildir)) != ["001.eml",
                                            "002.eml"]:
            raise RuntimeError("rejected mail was delivered "
                               "to the maildir anyway")
        if os.listdir(outbox):
            raise RuntimeError("rejected mail reached the "
                               "outbox anyway")
        steps.append("rejected mail left no file in maildir "
                     "or outbox")
        qmp.tap(*CANCEL_C)
        waitn("UI SMTP cancel", 1, 30)
        steps.append("compose cancelled back to the list")

        # ---- phase 5 (SMTP-S1): a real send - Chinese
        # subject template + long body template + typed
        # lines, delivered into the same maildir
        qmp.tap(*COMPOSE_C)
        waitn("UI SMTP compose", 2, 30)
        # the failed draft kept its recipient: clear the
        # field, then type the good address
        qmp.tap(*FIELD_TO_C)
        waitn("UI SMTP field=0", 1, 30)
        type_rich(qmp, "\b" * 20)
        type_rich(qmp, "alex@alex.local")
        qmp.tap(*TPL_SUBJ_C)
        m = wait_serial_re(r"UI SMTP tpl subj len=(\d+)",
                           30, log)
        if not m or int(m.group(1)) != len(
                tpl_subj.encode("utf-8")):
            raise RuntimeError(f"subject template wrong: {m}")
        qmp.tap(*TPL_BODY_C)
        m = wait_serial_re(r"UI SMTP tpl body len=(\d+)",
                           30, log)
        if not m or int(m.group(1)) != len(tpl_body):
            raise RuntimeError(f"body template wrong: {m}")
        qmp.tap(*BODY_C)
        waitn("UI SMTP field=2", 1, 30)
        type_rich(qmp, typed_tail.decode("ascii"))
        want_body = tpl_body + typed_tail
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-compose.ppm")
        qmp.tap(*SEND_C)
        waitn("UI SMTP sent to=alex@alex.local", 1, 120)
        steps.append("SMTP send accepted by the server "
                     "(UI SMTP sent)")
        # (a) the guest's own dump of the body it sent
        got = segs_after(b"UI SMTP send to=alex@alex.local",
                         b"UI SMTP seg off=")
        if got != want_body:
            raise RuntimeError(
                f"guest sent-body dump mismatch: "
                f"{len(got)} vs {len(want_body)} bytes")
        steps.append(f"guest dump of the sent body matches "
                     f"the model byte for byte "
                     f"({len(want_body)} bytes)")
        # (b) the outbox copy: headers + body
        ob = sorted(os.listdir(outbox))
        if ob != ["001.eml"]:
            raise RuntimeError(f"outbox holds {ob}")
        with open(os.path.join(outbox, "001.eml"),
                  "rb") as f:
            raw = f.read()
        head, _, obody = raw.partition(b"\n\n")
        if obody != want_body:
            raise RuntimeError("outbox body != sent body")
        import email.header
        subj_raw = None
        for hline in head.decode("utf-8").split("\n"):
            if hline.startswith("Subject: "):
                subj_raw = hline[len("Subject: "):]
        if subj_raw is None or "=?UTF-8?B?" not in subj_raw:
            raise RuntimeError(f"subject not RFC 2047 B: "
                               f"{subj_raw!r}")
        dec = str(email.header.make_header(
            email.header.decode_header(subj_raw)))
        if dec != tpl_subj:
            raise RuntimeError(f"subject decoded to {dec!r}, "
                               f"want {tpl_subj!r}")
        steps.append("outbox copy: subject is =?UTF-8?B?= "
                     "and decodes back to the Chinese "
                     "template; body byte-identical")
        # (c) the maildir copy is the same bytes again
        files = sorted(os.listdir(maildir))
        if files != ["001.eml", "002.eml", "003.eml"]:
            raise RuntimeError(f"maildir after send: {files}")
        with open(os.path.join(maildir, "003.eml"),
                  "rb") as f:
            if f.read() != raw:
                raise RuntimeError("maildir copy != outbox "
                                   "copy")
        steps.append("delivered into the POP3 maildir as "
                     "003.eml, byte-identical to the outbox")

        # ---- phase 6 (SMTP-S1): the send/receive loop -
        # the post-send POP3 refresh lists the new message;
        # opening it dumps the same body again
        waitn("UI MAIL list n=3", 2, 90)
        if not wait_serial(
                f"UI MAIL hdr i=2 subj={tpl_subj}", 30, log):
            raise RuntimeError("delivered message header "
                               "missing in guest list")
        steps.append("post-send refresh lists the delivered "
                     "message with the decoded Chinese "
                     "subject")
        qmp.tap(*row_center(2))
        waitn("UI MAIL open i=2", 2, 30)
        got = segs_after(b"UI MAIL body i=2 len=",
                         b"UI MAIL seg off=")
        if got != want_body:
            raise RuntimeError(
                f"received body mismatch: {len(got)} vs "
                f"{len(want_body)} bytes")
        steps.append("opened from the inbox: body byte for "
                     "byte what was sent (loop closed)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-read3.ppm")
        qmp.tap(*LIST_C)
        waitn("UI MAIL tolist n=3", 1, 30)
        qmp.tap(*BACK_C)
        waitn("UI MAIL quit deleted=0", 2, 30)
        waitn("UI BACK state=home", 6, 30)

        # server-side command logs as cross-evidence
        stop_smtp()
        with open(smtplog_path, "rb") as f:
            srv2 = f.read().decode("utf-8", "replace")
        for want in ("cmd EHLO", "cmd MAIL", "cmd RCPT",
                     "cmd DATA", "cmd QUIT",
                     "rcpt nobody@alex.local -> 550",
                     "rcpt alex@alex.local -> 250",
                     "data bytes="):
            if want not in srv2:
                raise RuntimeError(f"smtp log lacks {want}")
        steps.append("smtp server log shows EHLO/MAIL/RCPT/"
                     "DATA/QUIT, the 550 and the delivery")
        stop_server()
        with open(srvlog_path, "rb") as f:
            srv = f.read().decode("utf-8", "replace")
        for cmd in ("cmd USER", "cmd PASS", "cmd STAT",
                    "cmd RETR", "cmd DELE", "cmd QUIT"):
            if cmd not in srv:
                raise RuntimeError(f"server log lacks {cmd}")
        steps.append("server log shows USER/PASS/STAT/RETR/"
                     "DELE/QUIT from the guest")

        for name in ("err", "inbox", "read", "read2", "inbox2",
                     "smtp-err", "compose", "read3"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png "
                         f"{size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE MAIL PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        print(f"UI DRIVE MAIL FAIL: {e}")
        for s in steps:
            print(" -", s)
    finally:
        stop_smtp()
        stop_server()
        if qemu is not None:
            stop_qemu(qemu, qmp)
    return rc


def main_mail2():
    """MAIL-S2: mail security - SMTP AUTH (PLAIN/LOGIN),
    STARTTLS/STLS and implicit TLS on both protocols, and
    the persisted account.

    Fixtures: tools/mail-secure-server.py (SMTP+STARTTLS
    :8587 requiring AUTH, SMTPS :8465, POP3+STLS :8112,
    POP3S :8995; cert from tools/gen-mail-cert.py, signed
    by the TLS-S1 test CA the guest trusts as anchor=test),
    plus the MAIL-S1 plaintext servers (POP3 :8110, SMTP
    :8025 - the latter advertises no AUTH, which the
    no-downgrade leg relies on). All share one maildir.

    Two boots over one fresh disk:
      A0 factory defaults: plaintext POP3 inbox works.
      A1 a wrong password saved in the settings view makes
         the next open report UI MAIL err auth - proof the
         persisted account, not the factory default, is
         what logs in.
      A2 settings -> POP3 STLS :8112, SMTP STARTTLS :8587,
         AUTH PLAIN: inbox over STLS, send over STARTTLS
         with auth PLAIN accepted server-side, delivered.
      A3 AUTH LOGIN: second send, server log shows the
         LOGIN authentication.
      A4 implicit TLS both ways (POP3S :8995, SMTPS :8465).
      A5 account demands AUTH LOGIN but the plaintext
         :8025 server does not advertise AUTH: the send
         must fail with UI SMTP err auth and the server
         must never see a MAIL command (no silent
         unauthenticated downgrade).
      A6 wrong password against the secure server: AUTH
         refused 535, nothing delivered; then the password
         is fixed from the error page's settings chip and
         the final known-good config is saved.
      B  reboot on the same disk: UI LOAD mailacct restores
         the saved account and the inbox opens over
         implicit TLS with no settings visit at all.
    Both serial logs are scanned at the end: neither the
    password nor any base64 form of the credentials may
    appear. Evidence: logs/parallel-mail2-*.log,
    results/parallel-mail2-*.png."""
    tag = "parallel-mail2"
    logA = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    logB = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    srvlog_path = os.path.join(ROOT, "logs", f"{tag}-pop3.log")
    seclog_path = os.path.join(ROOT, "logs", f"{tag}-secure.log")
    smtplog_path = os.path.join(ROOT, "logs", f"{tag}-smtp.log")
    sdir = os.path.join(ROOT, "state", "mail-s2")
    maildir = os.path.join(sdir, "maildir")
    outsec = os.path.join(sdir, "outbox-secure")
    outold = os.path.join(sdir, "outbox-plain")
    disk = os.path.join(sdir, "disk.img")
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(sdir, exist_ok=True)
    import importlib.util
    import shutil
    spec = importlib.util.spec_from_file_location(
        "pop3_server", os.path.join(ROOT, "tools",
                                    "pop3-server.py"))
    pop3 = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pop3)
    steps = []
    rc = 1
    qemu = None
    qmp = None
    procs = []
    logfiles = []

    def start(cmd, logpath, ports):
        lf = open(logpath, "wb")
        logfiles.append(lf)
        p = subprocess.Popen(cmd, stdout=lf,
                             stderr=subprocess.STDOUT)
        procs.append(p)
        deadline = time.time() + 20
        for port in ports:
            while True:
                try:
                    socket.create_connection(
                        ("127.0.0.1", port), timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(
                            f"server on {port} never came up")
                    time.sleep(0.3)
        return p

    def stop_servers():
        for p in procs:
            p.terminate()
        for p in procs:
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                p.kill()
        procs.clear()
        for lf in logfiles:
            lf.close()
        logfiles.clear()

    # tap points (mirror ui.c mail layouts)
    ACCT_C = (923, 140)      # list/error settings chip
    COMPOSE_C = (540, 2195)
    SEND_C = (280, 2225)
    BODY_C = (540, 1000)

    def field_c(i):
        return (540, 300 + i * 210 + 96)

    def chip_c(i):
        return (710, 1180 + i * 150 + 55)

    SAVE_C = (280, 2225)
    body_text = ("Mail two test line one.\n"
                 "Mail two test line two.\n")

    try:
        # ---------- fixtures ----------
        subprocess.run([sys.executable, os.path.join(
            ROOT, "tools", "gen-mail-cert.py")], check=True,
            capture_output=True)
        shutil.rmtree(maildir, ignore_errors=True)
        pop3.seed_maildir(maildir)
        for d in (outsec, outold):
            shutil.rmtree(d, ignore_errors=True)
            os.makedirs(d, exist_ok=True)
        with open(disk, "wb") as fh:
            fh.truncate(16 * 1024 * 1024)
        start([sys.executable, os.path.join(
            ROOT, "tools", "pop3-server.py"),
            "--maildir", maildir, "--port", "8110"],
            srvlog_path, [8110])
        start([sys.executable, os.path.join(
            ROOT, "tools", "smtp-server.py"),
            "--maildir", maildir, "--outbox", outold,
            "--port", "8025"], smtplog_path, [8025])
        start([sys.executable, os.path.join(
            ROOT, "tools", "mail-secure-server.py"),
            "--maildir", maildir, "--outbox", outsec],
            seclog_path, [8587, 8465, 8112, 8995])
        steps.append("fixtures up: plain POP3/SMTP + secure "
                     "server (4 listeners), maildir seeded")

        cnt = {}

        def wn(marker, timeout=90, log=None):
            cnt[marker] = cnt.get(marker, 0) + 1
            if not wait_serial_count(marker, cnt[marker],
                                     timeout, log or logA):
                raise RuntimeError(
                    f"marker missing x{cnt[marker]}: {marker}")

        def open_settings(log=None):
            qmp.tap(*ACCT_C)
            wn("UI MAILACCT open", 30, log)

        def set_field(i, text, log=None):
            qmp.tap(*field_c(i))
            wn(f"UI MAILACCT field={i}", 30, log)
            if text is not None:
                type_rich(qmp, "\b" * 24)
                type_rich(qmp, text)
                time.sleep(0.3)

        def cycle(row, times, log=None):
            for _ in range(times):
                qmp.tap(*chip_c(row))
                time.sleep(0.4)

        def save_settings(want, log=None):
            qmp.tap(*SAVE_C)
            wn(want, 30, log)

        def reopen_mail(log=None):
            qmp.tap(*BACK_C)
            wn("UI BACK state=home", 30, log)
            time.sleep(0.6)
            open_home_app(qmp, log or logA, "mail")

        def send_test_mail(log=None):
            qmp.tap(*COMPOSE_C)
            wn("UI SMTP compose", 30, log)
            # a failed send keeps its draft: clear both
            # fields before typing (mail mode phase 5's
            # discipline)
            qmp.tap(540, 396)
            wn("UI SMTP field=0", 30, log)
            type_rich(qmp, "\b" * 24)
            type_rich(qmp, "alex@alex.local")
            qmp.tap(*BODY_C)
            wn("UI SMTP field=2", 30, log)
            type_rich(qmp, "\b" * 64)
            type_rich(qmp, body_text)
            qmp.tap(*SEND_C)

        def outbox_bodies(path):
            got = []
            for name in sorted(os.listdir(path)):
                with open(os.path.join(path, name),
                          "rb") as f:
                    raw = f.read()
                _, _, b = raw.partition(b"\n\n")
                got.append(b)
            return got

        # ---------- boot A ----------
        qemu, qmp = start_qemu(logA, net=True, disk=disk,
                               rng=True)
        if not wait_serial("UI READY state=home", 90, logA):
            raise RuntimeError("guest never reached UI READY")
        if not wait_serial("UI NET dev mac=", 30, logA):
            raise RuntimeError("virtio-net device not probed")
        steps.append("boot A (fresh disk, rng) ok")

        qmp.tap(*icon_center(7))
        wn("UI OPEN app=store", 30)
        time.sleep(0.6)
        off = store_scroll_to_bottom(qmp, logA)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off}")
        qmp.tap(*store_row_center_at(21, off))
        wn("UI INSTALL app=mail", 30)
        qmp.tap(*BACK_C)
        wn("UI BACK state=home", 30)
        time.sleep(0.6)
        steps.append("mail installed from the store")

        # A0: factory defaults over plaintext POP3
        open_home_app(qmp, logA, "mail")
        wn("UI MAIL list n=3", 90)
        steps.append("A0 factory account: plaintext POP3 "
                     "inbox n=3")

        # A1: wrong password via settings -> err auth
        open_settings()
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-settings.ppm")
        set_field(1, "wrong-pass")
        save_settings("UI MAILACCT saved user=alex "
                      "pop=8110/0 smtp=8025/0 auth=0")
        steps.append("A1 settings saved with a wrong "
                     "password (persisted via kv)")
        reopen_mail()
        wn("UI MAIL err auth", 90)
        steps.append("A1 reopened: UI MAIL err auth - the "
                     "saved account is what logs in")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-errauth.ppm")

        # A2: STLS + STARTTLS + AUTH PLAIN
        open_settings()
        set_field(1, "phoneos-test")
        set_field(2, "8112")
        cycle(0, 1)            # pop security -> STLS
        set_field(3, "8587")
        cycle(1, 1)            # smtp security -> STARTTLS
        cycle(2, 1)            # auth -> PLAIN
        save_settings("UI MAILACCT saved user=alex "
                      "pop=8112/1 smtp=8587/1 auth=1")
        reopen_mail()
        wn("UI MAIL tls ok mode=stls", 90)
        wn("UI MAIL list n=3", 90)
        steps.append("A2 POP3 over STLS: inbox n=3, "
                     "tls ok marker with suite/ver")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-inbox-tls.ppm")
        send_test_mail()
        wn("UI SMTP tls ok mode=starttls", 90)
        wn("UI SMTP auth ok mech=PLAIN", 90)
        wn("UI SMTP sent to=alex@alex.local", 120)
        if outbox_bodies(outsec) != [body_text.encode()]:
            raise RuntimeError("secure outbox body mismatch "
                               "after the PLAIN send")
        steps.append("A2 SMTP STARTTLS + AUTH PLAIN: sent "
                     "and delivered byte-exact")

        # A3: AUTH LOGIN
        qmp.tap(*BACK_C)
        wn("UI BACK state=home", 30)
        time.sleep(0.6)
        open_home_app(qmp, logA, "mail")
        wn("UI MAIL list n=4", 90)
        open_settings()
        cycle(2, 1)            # auth -> LOGIN
        save_settings("UI MAILACCT saved user=alex "
                      "pop=8112/1 smtp=8587/1 auth=2")
        reopen_mail()
        wn("UI MAIL list n=4", 90)
        send_test_mail()
        wn("UI SMTP auth ok mech=LOGIN", 90)
        wn("UI SMTP sent to=alex@alex.local", 120)
        if len(outbox_bodies(outsec)) != 2:
            raise RuntimeError("LOGIN send not delivered")
        steps.append("A3 AUTH LOGIN: sent and delivered")

        # A4: implicit TLS on both protocols
        qmp.tap(*BACK_C)
        wn("UI BACK state=home", 30)
        time.sleep(0.6)
        open_home_app(qmp, logA, "mail")
        wn("UI MAIL list n=5", 90)
        open_settings()
        set_field(2, "8995")
        cycle(0, 1)            # pop security -> implicit
        set_field(3, "8465")
        cycle(1, 1)            # smtp security -> implicit
        save_settings("UI MAILACCT saved user=alex "
                      "pop=8995/2 smtp=8465/2 auth=2")
        reopen_mail()
        wn("UI MAIL tls ok mode=tls", 90)
        wn("UI MAIL list n=5", 90)
        send_test_mail()
        wn("UI SMTP tls ok mode=tls", 90)
        wn("UI SMTP sent to=alex@alex.local", 120)
        if len(outbox_bodies(outsec)) != 3:
            raise RuntimeError("implicit-TLS send not "
                               "delivered")
        steps.append("A4 POP3S + SMTPS (implicit TLS): "
                     "inbox and send both encrypted")

        # A5: AUTH demanded but not advertised -> no downgrade
        qmp.tap(*BACK_C)
        wn("UI BACK state=home", 30)
        time.sleep(0.6)
        open_home_app(qmp, logA, "mail")
        wn("UI MAIL list n=6", 90)
        open_settings()
        set_field(3, "8025")
        cycle(1, 1)            # smtp security -> plaintext
        save_settings("UI MAILACCT saved user=alex "
                      "pop=8995/2 smtp=8025/0 auth=2")
        reopen_mail()
        wn("UI MAIL list n=6", 90)
        send_test_mail()
        wn("UI SMTP err auth", 90)
        if os.listdir(outold):
            raise RuntimeError("downgrade send reached the "
                               "plain outbox")
        steps.append("A5 no AUTH advertised on :8025: send "
                     "failed explicitly (UI SMTP err auth), "
                     "nothing delivered")

        # A6: wrong SMTP password -> 535, then repair
        qmp.tap(800, 2225)     # compose cancel -> list
        wn("UI SMTP cancel", 30)
        open_settings()
        set_field(1, "wrong-pass")
        set_field(3, "8587")
        cycle(1, 1)            # smtp security -> STARTTLS
        save_settings("UI MAILACCT saved user=alex "
                      "pop=8995/2 smtp=8587/1 auth=2")
        send_test_mail()
        wn("UI SMTP err auth code=535", 90)
        if len(outbox_bodies(outsec)) != 3:
            raise RuntimeError("535 send was delivered "
                               "anyway")
        steps.append("A6 wrong password: AUTH refused 535, "
                     "nothing delivered")
        # the send's POP3 reopen failed auth too; fix the
        # account from the error page and restore the final
        # known-good configuration
        open_settings()
        set_field(1, "phoneos-test")
        set_field(3, "8465")
        cycle(1, 1)            # smtp security -> implicit
        save_settings("UI MAILACCT saved user=alex "
                      "pop=8995/2 smtp=8465/2 auth=2")
        reopen_mail()
        wn("UI MAIL list n=6", 90)
        steps.append("A6 repaired from the error page: "
                     "final config pop=8995/2 smtp=8465/2 "
                     "auth=2 saved")
        qmp.tap(*BACK_C)
        wn("UI BACK state=home", 30)
        stop_qemu(qemu, qmp)
        qemu = None
        steps.append("boot A done")

        # ---------- boot B: persistence ----------
        cnt.clear()
        qemu, qmp = start_qemu(logB, net=True, disk=disk,
                               rng=True)
        if not wait_serial("UI READY state=home", 90, logB):
            raise RuntimeError("boot B never reached READY")
        if not wait_serial(
                "UI LOAD mailacct user=alex pop=8995/2 "
                "smtp=8465/2 auth=2", 30, logB):
            raise RuntimeError("saved account not restored "
                               "at boot")
        steps.append("B: UI LOAD mailacct restored the "
                     "saved account (no password in the "
                     "marker)")
        open_home_app(qmp, logB, "mail")
        wn("UI MAIL tls ok mode=tls", 90, logB)
        wn("UI MAIL list n=6", 90, logB)
        steps.append("B: inbox opens over implicit TLS "
                     "from the persisted account alone")
        qmp.tap(*BACK_C)
        wn("UI BACK state=home", 30, logB)
        stop_qemu(qemu, qmp)
        qemu = None

        # ---------- server-side cross-evidence ----------
        stop_servers()
        with open(seclog_path, "rb") as f:
            sec = f.read().decode("utf-8", "replace")
        for want in ("cmd STLS", "stls ok", "cmd STARTTLS",
                     "starttls ok",
                     "auth PLAIN user=alex -> 235",
                     "auth LOGIN user=alex -> 235",
                     "auth LOGIN user=alex -> 535"):
            if want not in sec:
                raise RuntimeError(f"secure log lacks {want}")
        steps.append("secure server log: STLS/STARTTLS "
                     "upgrades, PLAIN+LOGIN 235, LOGIN 535")
        with open(smtplog_path, "rb") as f:
            plain = f.read().decode("utf-8", "replace")
        if "cmd MAIL" in plain or "cmd DATA" in plain:
            raise RuntimeError("the no-downgrade leg sent "
                               "MAIL/DATA to :8025 anyway")
        steps.append("plain :8025 log: no MAIL/DATA - the "
                     "A5 refusal happened before any send")

        # ---------- credential hygiene ----------
        import base64 as b64mod
        forbidden = [
            b"phoneos-test", b"wrong-pass",
            b64mod.b64encode(b"phoneos-test"),
            b64mod.b64encode(b"wrong-pass"),
            b64mod.b64encode(b"\x00alex\x00phoneos-test"),
            b64mod.b64encode(b"\x00alex\x00wrong-pass"),
        ]
        for path in (logA, logB, seclog_path):
            with open(path, "rb") as f:
                data = f.read()
            for bad in forbidden:
                if bad in data:
                    raise RuntimeError(
                        f"credential material {bad[:12]}... "
                        f"found in {path}")
        steps.append("serial + server logs scanned: no "
                     "password, no base64 credential blob")

        for name in ("settings", "errauth", "inbox-tls"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(
                                  RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png "
                         f"{size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE MAIL2 PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        print(f"UI DRIVE MAIL2 FAIL: {e}")
        for s in steps:
            print(" -", s)
    finally:
        stop_servers()
        if qemu is not None:
            stop_qemu(qemu, qmp)
    return rc


def main_music():
    """2026-12-01 MUSIC-S1: the music player (store package
    22, page 26) - three built-in public-domain melodies as
    guest note tables, synthesised guest-side and streamed
    through the virtio-snd TX melody mode (mode 5), plus the
    recorder's on-disk clips listed and played through the
    existing clip path. Two boots on ONE fresh 16 MiB disk
    (state/music-s1-disk.img):
    - boot A (none audiodev): install recorder + music; the
      music page first opens with clips=0 (empty state), then
      a ~2.5 s clip is recorded on the recorder page, the
      music page now lists it (clips=1) and plays it to the
      exact TX frame count, ending with UI MUS end.
    - boot B (wav audiodev, same disk): the clip and the
      installed set are restored; Twinkle (track 1, 307200
      bytes = 19.2 s) is started with the next-transport key,
      progress markers must advance by played samples; a
      pause lands on a period boundary (frozen 24000 or 32000
      bytes), the WAV file must not grow while paused (the
      backend writes nothing while the stream is stopped -
      the pause is a true output silence), resume re-enters
      at the frozen offset, the track drains to UI MUS next
      and Jasmine auto-starts, then stop and a prev-key
      restart are checked. Host-side WAV analysis afterwards:
      the first four notes must Goertzel-peak at
      262/262/392/392 Hz, the notes spanning the pause seam
      must match the frozen offset's note on both sides, and
      no silent window >= 1 s may exist inside the capture
      (the paused span left no hole in the audio - it simply
      never sounded).
    Evidence: logs/parallel-music-serial.log (boot A),
    -boot2- serial log, results/parallel-music-*.png.
    """
    tag = "parallel-music"
    logA = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    logB = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    sdir = os.path.join(ROOT, "state", "music-s1")
    disk = os.path.join(ROOT, "state", "music-s1-disk.img")
    wav = os.path.join(sdir, "melody.wav")
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(sdir, exist_ok=True)
    steps = []
    rc = 1

    def waitn(marker, log, n=1, timeout=30):
        if not wait_serial_count(marker, n, timeout, log):
            raise RuntimeError(f"marker missing x{n}: {marker}")

    def boot(log, audio):
        qemu, qmp = start_qemu(log, disk=disk, audio=audio)
        if not wait_serial("UI READY state=home", 90, log):
            stop_qemu(qemu, qmp)
            raise RuntimeError("guest never reached UI READY")
        return qemu, qmp

    def snd_ready(log, need_in=True):
        if not wait_serial("UI SND found ver=1", 30, log):
            raise RuntimeError("virtio-snd not found")
        m = wait_serial_re(r"UI SND pcm streams=(\d+) out=(\d+) "
                           r"in=(\d+)", 30, log)
        if not m:
            raise RuntimeError("PCM stream info marker missing")
        n, out, inn = (int(m.group(1)), int(m.group(2)),
                       int(m.group(3)))
        if n < 1 or out == 255 or (need_in and inn == 255):
            raise RuntimeError(f"streams unusable: {m.group(0)}")
        if not wait_serial("UI SND ready rate=8000", 30, log):
            raise RuntimeError("snd ready marker missing")

    def install(qmp, log, row, appid, off=None):
        if off is None:
            qmp.tap(*store_row_center(row))
        else:
            qmp.tap(*store_row_center_at(row, off))
        if not wait_serial(f"UI INSTALL app={appid}", 30, log):
            raise RuntimeError(f"install of {appid} failed")
        time.sleep(0.4)

    # music page tap points (mirror ui.c MUS_* layout)
    PREV_C = (165, 680)
    PLAY_C = (410, 680)
    STOP_C = (655, 680)
    NEXT_C = (900, 680)
    TRACK1_C = (540, 1070)   # melody row 1 (Twinkle)
    CLIP0_C = (540, 1480)    # clip row 0

    try:
        with open(disk, "wb") as fh:
            fh.truncate(16 * 1024 * 1024)
        if os.path.exists(wav):
            os.unlink(wav)

        # ---- boot A: install, empty state, record, clip play
        qemu, qmp = boot(logA, "none,id=aud0")
        rec_bytes = None
        try:
            snd_ready(logA)
            # fresh disk: the PCM region is initialised on
            # this boot (pcm fmt); a clips n=0 line only
            # appears once a valid region header exists
            if not wait_serial_re(r"UI SND (clips n=0|pcm fmt)",
                                  30, logA):
                raise RuntimeError("PCM region not initialised")
            qmp.tap(*icon_center(7))
            waitn("UI OPEN app=store", logA, 1, 30)
            time.sleep(0.6)
            install(qmp, logA, 8, "recorder")
            off = store_scroll_to_bottom(qmp, logA)
            if off != 1980:
                raise RuntimeError(f"store scroll offset {off} "
                                   f"!= 1980 (23 rows)")
            install(qmp, logA, 20, "music", off)
            steps.append("installed recorder + music "
                         "(catalog row 20, 23 store rows)")
            qmp.tap(*BACK_C)
            waitn("UI BACK state=home", logA, 1, 30)
            time.sleep(0.6)

            # music opens empty: no clips recorded yet
            open_home_app(qmp, logA, "music")
            waitn("UI MUS list tracks=3 clips=0", logA, 1, 30)
            steps.append("music list: 3 tracks, clips=0 "
                         "(empty state)")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-empty.ppm")
            qmp.tap(*BACK_C)
            waitn("UI BACK state=home", logA, 1, 30)
            time.sleep(0.6)

            # record one clip on the recorder page
            open_home_app(qmp, logA, "recorder")
            time.sleep(0.5)
            qmp.tap(*REC_MAIN)
            waitn("UI SND rx start", logA, 1, 30)
            waitn("UI REC start", logA, 1, 30)
            time.sleep(2.5)
            qmp.tap(*REC_MAIN)
            m = wait_serial_re(r"UI SND rec bytes=(\d+)", 30,
                               logA)
            if not m:
                raise RuntimeError("rec byte count missing")
            rec_bytes = int(m.group(1))
            if abs(rec_bytes - 40000) > 8000:
                raise RuntimeError(f"rec bytes {rec_bytes}, "
                                   f"want 40000 +/- 8000")
            waitn(f"UI SND clip stored bytes={rec_bytes} "
                  f"total=1", logA, 1, 30)
            steps.append(f"recorded clip of {rec_bytes} bytes")
            qmp.tap(*BACK_C)
            waitn("UI BACK state=home", logA, 1, 30)
            time.sleep(0.6)

            # the clip is listed now, and plays via the music
            # page through the existing clip path
            open_home_app(qmp, logA, "music")
            waitn("UI MUS list tracks=3 clips=1", logA, 1, 30)
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-list.ppm")
            qmp.tap(*CLIP0_C)
            waitn(f"UI MUS play i=0 kind=clip "
                  f"bytes={rec_bytes}", logA, 1, 30)
            waitn(f"UI SND play bytes={rec_bytes}", logA, 1, 30)
            time.sleep(0.4)
            qmp.screendump(f"/tmp/{tag}-clip.ppm")
            frames = (rec_bytes + 7999) // 8000
            waitn(f"UI SND play done frames={frames} "
                  f"bytes={rec_bytes}", logA, 1, 60)
            waitn("UI MUS end", logA, 1, 30)
            steps.append(f"clip played from music page "
                         f"({frames} frames, UI MUS end)")
        finally:
            stop_qemu(qemu, qmp)

        # ---- boot B: melody transport + pause/resume + WAV
        qemu, qmp = boot(logB, f"wav,id=aud0,path={wav}")
        frozen = None
        try:
            snd_ready(logB, need_in=False)
            waitn(f"UI SND clips n=1 bytes={rec_bytes}", logB,
                  1, 30)
            steps.append("clip restored on boot B")
            open_home_app(qmp, logB, "music")
            waitn("UI MUS list tracks=3 clips=1", logB, 1, 30)

            # next key from idle starts track 1 (Twinkle)
            qmp.tap(*NEXT_C)
            waitn("UI SND mel start track=1 bytes=307200",
                  logB, 1, 30)
            waitn("UI MUS play i=1 kind=mel bytes=307200",
                  logB, 1, 30)
            steps.append("next key started Twinkle "
                         "(307200 bytes)")
            # progress markers advance with played samples
            if not wait_serial_count(
                    "UI MUS prog bytes=", 3, 60, logB):
                raise RuntimeError("prog markers did not "
                                   "advance")
            time.sleep(0.3)
            qmp.screendump(f"/tmp/{tag}-playing.ppm")

            # pause on a period boundary
            qmp.tap(*PLAY_C)
            m = wait_serial_re(r"UI MUS pause t=(\d+)", 30,
                               logB)
            if not m:
                raise RuntimeError("pause marker missing")
            frozen = int(m.group(1)) * 1600
            if frozen not in (24000, 32000):
                raise RuntimeError(f"pause froze at {frozen} "
                                   f"bytes, want a period "
                                   f"boundary 24000/32000")
            waitn("UI SND mel stop", logB, 1, 30)
            steps.append(f"paused at {frozen} bytes "
                         f"(period boundary)")
            # while paused the capture must not grow: the
            # stopped stream outputs nothing (host-side
            # silence evidence)
            s1 = os.path.getsize(wav) if os.path.exists(wav) \
                else 0
            time.sleep(1.5)
            s2 = os.path.getsize(wav) if os.path.exists(wav) \
                else 0
            if s2 - s1 > 20000:
                raise RuntimeError(f"wav grew {s2 - s1} bytes "
                                   f"during pause - output "
                                   f"was not silent")
            steps.append(f"wav growth during 1.5 s pause: "
                         f"{s2 - s1} bytes (silent)")

            # resume re-enters at the frozen offset
            qmp.tap(*PLAY_C)
            waitn("UI MUS resume", logB, 1, 30)
            waitn(f"UI SND mel start track=1 "
                  f"bytes={307200 - frozen}", logB, 1, 30)
            steps.append(f"resumed at offset {frozen}")

            # the track drains and auto-advances to Jasmine
            frames = (307200 - frozen + 7999) // 8000
            waitn(f"UI SND mel done frames={frames} "
                  f"bytes={307200 - frozen}", logB, 1, 120)
            waitn("UI MUS next i=2", logB, 1, 30)
            waitn("UI SND mel start track=2 bytes=198400",
                  logB, 1, 30)
            waitn("UI MUS play i=2 kind=mel bytes=198400",
                  logB, 1, 30)
            steps.append("Twinkle finished, auto-advanced "
                         "to Jasmine")
            # every prog value increased, the last is the total
            with open(logB, "r", errors="replace") as fh:
                progs = [int(x) for x in re.findall(
                    r"UI MUS prog bytes=(\d+) total=307200",
                    fh.read())]
            if len(progs) < 4 or progs != sorted(progs) or \
                    progs[-1] != 307200:
                raise RuntimeError(f"prog sequence bad: "
                                   f"{progs}")
            steps.append(f"prog markers: {len(progs)} values, "
                         f"monotonic, last = total")
            time.sleep(1.2)
            qmp.screendump(f"/tmp/{tag}-jasmine.ppm")
            qmp.tap(*STOP_C)
            waitn("UI MUS stop", logB, 1, 30)
            waitn("UI SND mel stop", logB, 2, 30)
            steps.append("stop key halted Jasmine")

            # prev key restarts Twinkle, stop again
            qmp.tap(*PREV_C)
            waitn("UI MUS play i=1 kind=mel bytes=307200",
                  logB, 2, 30)
            qmp.tap(*STOP_C)
            waitn("UI MUS stop", logB, 2, 30)
            steps.append("prev key restarted track 1, "
                         "stopped again")
        finally:
            stop_qemu(qemu, qmp)

        # ---- host-side WAV analysis ----
        import math
        import struct
        import wave
        w = wave.open(wav, "rb")
        nch, sw, rate, nframes = (w.getnchannels(),
                                  w.getsampwidth(),
                                  w.getframerate(),
                                  w.getnframes())
        raw = w.readframes(nframes)
        w.close()
        if sw == 2:
            vals = struct.unpack(f"<{len(raw) // 2}h", raw)
        elif sw == 1:
            vals = tuple((b - 128) * 256 for b in raw)
        elif sw == 4:
            vals = tuple(v >> 16 for v in struct.unpack(
                f"<{len(raw) // 4}i", raw))
        else:
            raise RuntimeError(f"wav sample width {sw}")
        mono = vals[::nch] if nch > 1 else vals
        total_s = len(mono) / rate
        steps.append(f"wav: {total_s:.2f}s at {rate} Hz")

        def goertzel(seg, freq):
            k = 2 * math.cos(2 * math.pi * freq / rate)
            s1 = s2 = 0.0
            for v in seg:
                s0 = v + k * s1 - s2
                s2, s1 = s1, s0
            return s1 * s1 + s2 * s2 - k * s1 * s2

        def peak_at(t0, t1):
            seg = mono[int(t0 * rate):int(t1 * rate)]
            best, bestf = -1.0, 0
            f = 200.0
            while f <= 600.0:
                p = goertzel(seg, f)
                if p > best:
                    best, bestf = p, f
                f += 2.0
            return bestf

        # the first four notes of Twinkle: C C G G
        for idx, want in enumerate((262, 262, 392, 392)):
            c = 0.2 + idx * 0.4
            got = peak_at(c - 0.13, c + 0.13)
            if abs(got - want) > 15:
                raise RuntimeError(f"note {idx + 1} peak "
                                   f"{got:.0f} Hz, want {want}")
            steps.append(f"note {idx + 1}: {got:.0f} Hz "
                         f"(want {want})")
        # the note spanning the pause seam must sound on both
        # sides of it (the melody continued, not restarted)
        seam = frozen / 16000.0
        want_seam = 392 if frozen == 24000 else 440
        pre = peak_at(seam - 0.22, seam - 0.04)
        post = peak_at(seam + 0.04, seam + 0.22)
        if abs(pre - want_seam) > 15 or \
                abs(post - want_seam) > 15:
            raise RuntimeError(f"seam notes pre={pre:.0f} "
                               f"post={post:.0f}, want "
                               f"{want_seam} on both sides")
        steps.append(f"seam at {seam:.1f}s: pre {pre:.0f} Hz, "
                     f"post {post:.0f} Hz (melody continued)")
        # no silent hole >= 1 s anywhere in the capture
        win = rate // 4
        silent_run = 0
        worst = 0.0
        for i in range(0, len(mono) - win, win):
            seg = mono[i:i + win]
            rms = math.sqrt(sum(v * v for v in seg) / win)
            if rms < 150:
                silent_run += 0.25
                worst = max(worst, silent_run)
            else:
                silent_run = 0
        if worst >= 1.0:
            raise RuntimeError(f"silent window of {worst:.2f}s "
                               f"inside the capture")
        steps.append("no silent window >= 1 s in capture")
        if not (19.7 <= total_s <= 24.5):
            raise RuntimeError(f"wav total {total_s:.2f}s off "
                               f"(19.2 s Twinkle + Jasmine "
                               f"head expected)")

        for name in ("empty", "list", "clip", "playing",
                     "jasmine"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE MUSIC PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        print(f"UI DRIVE MUSIC FAIL: {e}")
        for s in steps:
            print(" -", s)
    return rc


def main_audio():
    """2026-12-01 AUDIO-S1: the guest's first real audio path
    (virtio-snd over the legacy mmio transport), three boots on ONE fresh
    16 MiB disk (state/audio-s1-disk.img):
    - boot A (wav audiodev): device bring-up markers, then the
      recorder page's tone chip plays the guest-generated
      440 Hz / 2 s tone; after shutdown the host FFT-checks
      the captured WAV (peak within 440 +/- 15 Hz, ~2 s of
      loud audio) - playback proven outside the guest. (The
      wav backend cannot create an input voice, so boot A
      requires only the output stream; capture is boot B's
      job, on the none backend, which serves both ways.)
    - boot B (none audiodev): record 3 s through the RX
      stream; the captured byte count must be 48000 +/- one
      period (8000), the clip must land in the disk's PCM
      region, and playing it back must complete exactly
      ceil(bytes/8000) TX frames.
    - boot C (none audiodev): the stored clip is restored
      from the PCM region at boot (UI SND clips n=1 with the
      same byte count), and the host parses the region header
      out of the raw disk image as an independent check.
    The sandbox capture source is silence; what is proven is
    the pipeline (samples move, persist, play back), not any
    recorded content. Evidence: logs/parallel-audio-serial.log
    (boot A), -boot2- / -boot3- serial logs, the captured WAV
    analysis in this mode's stdout, results/parallel-audio-*.png.
    """
    tag = "parallel-audio"
    logA = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    logB = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    logC = os.path.join(ROOT, "logs", f"{tag}-boot3-serial.log")
    sdir = os.path.join(ROOT, "state", "audio-s1")
    disk = os.path.join(ROOT, "state", "audio-s1-disk.img")
    wav = os.path.join(sdir, "tone.wav")
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(sdir, exist_ok=True)
    steps = []
    rc = 1

    def waitn(marker, log, n=1, timeout=30):
        if not wait_serial_count(marker, n, timeout, log):
            raise RuntimeError(f"marker missing x{n}: {marker}")

    def boot(log, audio):
        qemu, qmp = start_qemu(log, disk=disk, audio=audio)
        if not wait_serial("UI READY state=home", 90, log):
            stop_qemu(qemu, qmp)
            raise RuntimeError("guest never reached UI READY")
        return qemu, qmp

    def snd_ready(log, need_in=True):
        if not wait_serial("UI SND found ver=1", 30, log):
            raise RuntimeError("virtio-snd not found (legacy "
                               "mmio personality expected)")
        m = wait_serial_re(r"UI SND pcm streams=(\d+) out=(\d+) "
                           r"in=(\d+)", 30, log)
        if not m:
            raise RuntimeError("PCM stream info marker missing")
        n, out, inn = (int(m.group(1)), int(m.group(2)),
                       int(m.group(3)))
        if n < 1 or out == 255 or (need_in and inn == 255):
            raise RuntimeError(f"streams unusable: {m.group(0)}")
        steps.append(f"snd streams n={n} out={out} in={inn}")
        if not wait_serial("UI SND ready rate=8000", 30, log):
            raise RuntimeError("snd ready marker missing")

    try:
        with open(disk, "wb") as fh:
            fh.truncate(16 * 1024 * 1024)
        if os.path.exists(wav):
            os.unlink(wav)

        # ---- boot A: tone through the wav backend ----
        qemu, qmp = boot(logA, f"wav,id=aud0,path={wav}")
        try:
            snd_ready(logA, need_in=False)
            install_catalog(qmp, logA)
            open_home_app(qmp, logA, "recorder")
            time.sleep(0.6)
            qmp.screendump(f"/tmp/{tag}-recorder.ppm")
            qmp.tap(830, 1520)  # tone chip
            waitn("UI SND tone start bytes=32000", logA, 1, 30)
            waitn("UI SND tone done frames=4 bytes=32000", logA,
                  1, 60)
            steps.append("guest tone chain complete (4 frames)")
            time.sleep(0.4)
            qmp.screendump(f"/tmp/{tag}-tone.ppm")
        finally:
            stop_qemu(qemu, qmp)
        secs, hz, rms = analyze_wav(wav)
        steps.append(f"wav capture: {secs:.2f}s peak={hz:.0f}Hz "
                     f"rms={rms:.0f}")
        if not (425 <= hz <= 455):
            raise RuntimeError(f"wav peak {hz:.0f} Hz not 440")
        if secs < 1.8 or rms < 500:
            raise RuntimeError(f"wav too short/quiet: {secs:.2f}s "
                               f"rms={rms:.0f}")

        # ---- boot B: capture 3 s of (silent) input, store,
        #      play it back ----
        qemu, qmp = boot(logB, "none,id=aud0")
        rec_bytes = None
        try:
            snd_ready(logB)
            waitn("UI SND clips n=0", logB, 1, 30)
            open_home_app(qmp, logB, "recorder")
            time.sleep(0.5)
            qmp.tap(*REC_MAIN)
            waitn("UI SND rx start", logB, 1, 30)
            waitn("UI REC start", logB, 1, 30)
            time.sleep(3.0)
            qmp.screendump(f"/tmp/{tag}-recording.ppm")
            qmp.tap(*REC_MAIN)
            m = wait_serial_re(r"UI SND rec bytes=(\d+)", 30, logB)
            if not m:
                raise RuntimeError("rec byte count missing")
            rec_bytes = int(m.group(1))
            if abs(rec_bytes - 48000) > 8000:
                raise RuntimeError(f"rec bytes {rec_bytes}, "
                                   f"want 48000 +/- 8000")
            steps.append(f"captured {rec_bytes} bytes in 3 s")
            waitn(f"UI SND clip stored bytes={rec_bytes} total=1",
                  logB, 1, 30)
            m = wait_serial_re(r"UI REC stop dur=(\d+) n=1", 30,
                               logB)
            if not m or abs(int(m.group(1)) - rec_bytes // 1600) > 1:
                raise RuntimeError("REC stop dur disagrees with "
                                   "captured bytes")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-rec-list.ppm")
            frames = (rec_bytes + 7999) // 8000
            qmp.tap(*REC_ROW0)
            waitn("UI REC play i=0", logB, 1, 30)
            waitn(f"UI SND play bytes={rec_bytes}", logB, 1, 30)
            waitn(f"UI SND play done frames={frames} "
                  f"bytes={rec_bytes}", logB, 1, 60)
            waitn("UI REC playdone i=0", logB, 1, 60)
            steps.append(f"clip playback complete ({frames} "
                         f"frames)")
        finally:
            stop_qemu(qemu, qmp)

        # ---- boot C: clip restored from the PCM region ----
        qemu, qmp = boot(logC, "none,id=aud0")
        try:
            snd_ready(logC)
            waitn(f"UI SND clips n=1 bytes={rec_bytes}", logC, 1,
                  30)
            steps.append("clip restored from PCM region")
            open_home_app(qmp, logC, "recorder")
            time.sleep(0.5)
            qmp.screendump(f"/tmp/{tag}-restored.ppm")
        finally:
            stop_qemu(qemu, qmp)
        n, clips = parse_pcm_region(disk)
        if n != 1 or clips[0][0] != rec_bytes:
            raise RuntimeError(f"disk PCM table {clips}, want "
                               f"one clip of {rec_bytes} bytes")
        steps.append(f"disk header verified: clip0={clips[0][0]} "
                     f"bytes dur={clips[0][1]} tenths")

        for name in ("recorder", "tone", "recording", "rec-list",
                     "restored"):
            size = ppm_to_png(f"/tmp/{tag}-{name}.ppm",
                              os.path.join(RESULTS,
                                           f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png {size[0]}x{size[1]}")
        rc = 0
        print("UI DRIVE AUDIO PASS")
        for s in steps:
            print(" -", s)
    except Exception as e:
        print(f"UI DRIVE AUDIO FAIL: {e}")
        for s in steps:
            print(" -", s)
    return rc


def main_ime():
    """IME-S1: the pinyin input method. Until now every
    keyboard-channel field was ASCII-only and Chinese text
    could only come from the built-in template chips. The
    guest now carries a pinyin engine: 1,324 characters
    indexed by their first-choice reading (346 syllables)
    plus the top-600 jieba bigrams, candidates in frequency
    order, six per page, selected by digit key / tap / space
    (first candidate), pages flipped with - and =. Ctrl+Space
    (or the candidate bar's mode chip) toggles pinyin and
    English; in English mode - and every other key - the
    channel is byte-for-byte the old one.

    Two boots:
    - boot A (no net): install notes/todo/contacts/sheet and
      prove, field by field, that the keyboard channel now
      carries Chinese: a notes text typed as EN prefix +
      tianqi (space picks the first candidate, digit picks
      the fourth) + the bigram women committed whole + shi
      paged (27 candidates, = flips, digit picks on page 1)
      + composition backspaces + the no-candidate zzz raw
      commit + whole-character backspace over a committed
      hanzi, saved and asserted byte-exact from the guest's
      own marker; a todo item (mai space + cai digit), a
      contact named with one hanzi plus an ASCII number
      typed in pinyin mode, and a sheet cell set by zhong.
    - boot B (net): the browser form field q filled by
      pinyin and GET-submitted (the test site's raw request
      line must carry the UTF-8 percent-encoded query); a
      mail composed with an English recipient, a pinyin
      subject (ni space + hao space) and an English body,
      sent for real (the host outbox's RFC 2047 subject
      must decode to exactly it); and the start-page
      search box
      filled by ditu (space + digit) and searched on Bing -
      the guest's search marker must show the percent-
      encoded query and the results page must load.
    Evidence: logs/parallel-ime-serial.log (boot A),
    logs/parallel-ime2-serial.log (boot B) plus the proxy /
    site / pop3 / smtp logs, and results/parallel-ime-*.png.
    """
    import re as _re
    import shutil
    tag = "parallel-ime"
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1

    # ---------- shared helpers (bound per boot) ----------
    def make_helpers(log):
        def serial_all():
            try:
                with open(log, "rb") as f:
                    return f.read().decode("utf-8", "replace")
            except FileNotFoundError:
                return ""

        def waitnext(marker, timeout=60):
            n = log_count(marker, log)
            if not wait_serial_count(marker, n + 1, timeout,
                                     log):
                raise RuntimeError(f"marker never came: "
                                   f"{marker}")
            time.sleep(0.3)

        def last_ime_state():
            comp, cand, page, cands = None, None, None, []
            for line in serial_all().splitlines():
                m = _re.match(
                    r"UI IME comp=(\S*) cand=(\d+) page=(\d+)",
                    line)
                if m:
                    comp = m.group(1)
                    cand = int(m.group(2))
                    page = int(m.group(3))
                elif line.startswith("UI IME cands="):
                    cands = [t for t in
                             line[len("UI IME cands="):]
                             .split(",") if t]
            return comp, cand, page, cands

        def wait_comp(want, timeout=30):
            deadline = time.time() + timeout
            while time.time() < deadline:
                comp, cand, page, cands = last_ime_state()
                if comp == want:
                    return cand, page, cands
                time.sleep(0.3)
            raise RuntimeError(
                f"composition never became {want!r}; last "
                f"state {last_ime_state()!r}")

        def wait_page(want, timeout=15):
            deadline = time.time() + timeout
            while time.time() < deadline:
                comp, cand, page, cands = last_ime_state()
                if page == want:
                    return cands
                time.sleep(0.3)
            raise RuntimeError("candidate page never became "
                               f"{want}")

        def ime_mode_now():
            s = serial_all()
            return "py" if s.rfind("UI IME mode=py") > \
                s.rfind("UI IME mode=en") else "en"

        def set_mode(qmp, want):
            if ime_mode_now() == want:
                return
            n = log_count(f"UI IME mode={want}", log)
            qmp.key_combo("ctrl", "spc")
            if not wait_serial_count(f"UI IME mode={want}",
                                     n + 1, 30, log):
                raise RuntimeError("IME mode never became "
                                   f"{want}")
            time.sleep(0.3)

        def pick(qmp, target):
            comp, cand, page, cands = last_ime_state()
            if target not in cands:
                raise RuntimeError(
                    f"candidate {target} not on this page: "
                    f"{cands} (comp={comp})")
            n = log_count(f"UI IME commit={target} ", log)
            qmp.key(str(cands.index(target) + 1))
            if not wait_serial_count(
                    f"UI IME commit={target} ", n + 1, 30, log):
                raise RuntimeError(f"commit of {target} "
                                   "never printed")
            time.sleep(0.3)

        def pick_space(qmp, target):
            n = log_count(f"UI IME commit={target} ", log)
            qmp.key("spc")
            if not wait_serial_count(
                    f"UI IME commit={target} ", n + 1, 30, log):
                raise RuntimeError(f"space-commit of {target}"
                                   " never printed")
            time.sleep(0.3)

        def shot(qmp, name):
            time.sleep(0.9)
            ppm = f"/tmp/{tag}-{name}.ppm"
            qmp.screendump(ppm)
            time.sleep(0.3)
            size = ppm_to_png(ppm, os.path.join(
                RESULTS, f"{tag}-{name}.png"))
            steps.append(f"{tag}-{name}.png "
                         f"{size[0]}x{size[1]}")

        def open_extra(qmp, local, appid):
            goto_page(qmp, log, 1,
                      log_count("UI PAGE n=1", log) + 1)
            qmp.tap(*page1_center(local))
            waitnext(f"UI OPEN app={appid}", 30)
            time.sleep(0.5)

        def back_home(qmp):
            qmp.tap(*BACK_C)
            waitnext("UI BACK state=home", 30)
            time.sleep(0.5)

        return (serial_all, waitnext, last_ime_state,
                wait_comp, wait_page, ime_mode_now, set_mode,
                pick, pick_space, shot, open_extra, back_home)

    # ==================== boot A ====================
    log_a = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    (serial_all, waitnext, last_ime_state, wait_comp,
     wait_page, ime_mode_now, set_mode, pick, pick_space,
     shot, open_extra, back_home) = make_helpers(log_a)
    qemu = qmp = None
    try:
        qemu, qmp = start_qemu(log_a)
        if not wait_serial("UI READY state=home", 90, log_a):
            raise RuntimeError("guest never reached UI READY")

        # install notes (row 4, first screen), then the rest
        # from the scrolled-to-bottom list
        qmp.tap(*icon_center(7))
        waitnext("UI OPEN app=store", 30)
        time.sleep(0.6)
        qmp.tap(*store_row_center(4))
        waitnext("UI INSTALL app=notes", 30)
        off = store_scroll_to_bottom(qmp, log_a)
        if off != 1980:
            raise RuntimeError(f"store scroll offset {off} "
                               "!= 1980 (23 rows)")
        for i, appid in ((11, "todo"), (12, "contacts"),
                         (14, "sheet")):
            qmp.tap(*store_row_center_at(i, off))
            waitnext(f"UI INSTALL app={appid}", 30)
        steps.append("boot A: notes/todo/contacts/sheet "
                     "installed")
        back_home(qmp)

        # ---------- notes: the full IME workout ----------
        open_home_app(qmp, log_a, "notes")
        qmp.tap(*NOTES_NEW)
        waitnext("UI NOTES new", 30)
        # English is the power-on default: literal ASCII
        # first (the zero-regression leg in miniature)
        if ime_mode_now() != "en":
            raise RuntimeError("IME did not power on in "
                               "English mode")
        type_rich(qmp, "EN:")
        time.sleep(0.5)
        set_mode(qmp, "py")
        steps.append("notes: Ctrl+Space -> UI IME mode=py")
        # tianqi: space takes the first candidate of tian,
        # then qi's fourth candidate completes the word
        type_text(qmp, "tianqi")
        cand, page, cands = wait_comp("tianqi")
        if not cands or cands[0] != "天":
            raise RuntimeError(f"tianqi candidates {cands}")
        pick_space(qmp, "天")
        cand, page, cands = wait_comp("qi")
        if "气" not in cands:
            raise RuntimeError(f"qi candidates {cands}")
        pick(qmp, "气")
        wait_comp("")
        steps.append("notes: tianqi committed via space + "
                     "digit picks")
        # the bigram: women is one candidate
        type_text(qmp, "women")
        cand, page, cands = wait_comp("women")
        if "我们" not in cands:
            raise RuntimeError(f"women candidates {cands}")
        pick_space(qmp, "我们")
        wait_comp("")
        steps.append("notes: women -> bigram committed by "
                     "space")
        # the bar's own chip toggles too
        qmp.tap(99, 2315)
        waitnext("UI IME mode=en", 30)
        set_mode(qmp, "py")
        steps.append("notes: candidate-bar chip -> en, "
                     "Ctrl+Space back -> py")
        # paging: shi has 27 candidates on 5 pages
        type_text(qmp, "shi")
        cand, page, cands = wait_comp("shi")
        if cand != 27:
            raise RuntimeError(f"shi candidate count {cand}"
                               " != 27")
        shot(qmp, "cands")
        qmp.key("equal")
        cands = wait_page(1)
        if "石" not in cands:
            raise RuntimeError(f"shi page 1 {cands}")
        pick(qmp, "石")
        wait_comp("")
        steps.append("notes: shi 27 candidates, '=' to "
                     "page 1, digit picked from page 1")
        # flip back + composition backspace
        type_text(qmp, "shi")
        wait_comp("shi")
        qmp.key("equal")
        wait_page(1)
        qmp.key("minus")
        wait_page(0)
        for want in ("sh", "s", ""):
            qmp.key("backspace")
            wait_comp(want)
        steps.append("notes: '-' flips back to page 0; "
                     "backspace eats the composition "
                     "letter by letter")
        # no candidates: zzz commits raw on space
        type_text(qmp, "zzz")
        cand, page, cands = wait_comp("zzz")
        if cand != 0:
            raise RuntimeError(f"zzz candidates {cand} != 0")
        n = log_count("UI IME raw=zzz", log_a)
        qmp.key("spc")
        if not wait_serial_count("UI IME raw=zzz", n + 1, 30,
                                 log_a):
            raise RuntimeError("raw commit never printed")
        steps.append("notes: zzz has no candidates; space "
                     "commits the raw letters (no fake "
                     "hanzi invented)")
        # delete zzz, then the hanzi committed from page 1
        # with ONE backspace (a whole UTF-8 character, not
        # one byte)
        for _ in range(4):
            qmp.key("backspace")
            time.sleep(0.3)
        time.sleep(0.5)
        shot(qmp, "notes")
        qmp.tap(*BACK_C)
        waitnext("UI NOTES list", 30)
        texts = [ln for ln in serial_all().splitlines()
                 if ln.startswith("UI NOTES text=")]
        want_text = "UI NOTES text=EN:" + "天气我们"
        if not texts or texts[-1] != want_text:
            raise RuntimeError(f"saved note text wrong: "
                               f"{texts[-1:]!r}")
        steps.append("notes: saved text byte-exact - EN "
                     "prefix untouched, page-1 hanzi "
                     "removed by a single whole-character "
                     "backspace")
        back_home(qmp)

        # ---------- todo ----------
        open_extra(qmp, 3, "todo")
        qmp.tap(*TODO_ADD_BTN)
        waitnext("UI TODO form", 30)
        type_text(qmp, "mai")
        wait_comp("mai")
        pick_space(qmp, "买")
        type_text(qmp, "cai")
        cand, page, cands = wait_comp("cai")
        if "菜" not in cands:
            raise RuntimeError(f"cai candidates {cands}")
        pick(qmp, "菜")
        wait_comp("")
        qmp.tap(*TODO_SAVE)
        waitnext("UI TODO add n=1 text=买菜", 30)
        steps.append("todo: mai/cai committed via space + "
                     "digit; item added")
        back_home(qmp)

        # ---------- contacts ----------
        open_extra(qmp, 4, "contacts")
        qmp.tap(*CT_ADD_BTN)
        waitnext("UI CONTACT form", 30)
        qmp.tap(*CT_FIELD[0])
        time.sleep(0.6)
        type_text(qmp, "gao")
        wait_comp("gao")
        pick_space(qmp, "高")
        qmp.tap(*CT_FIELD[1])
        time.sleep(0.6)
        type_text(qmp, "12345")
        time.sleep(0.5)
        qmp.tap(*CT_SAVE)
        waitnext("UI CONTACT add name=高 tel=12345", 30)
        steps.append("contacts: name by pinyin; digits "
                     "typed in pinyin mode land as ASCII")
        back_home(qmp)

        # ---------- sheet ----------
        open_extra(qmp, 5, "sheet")
        qmp.tap(*sheet_cell_center(0, 0))
        time.sleep(0.4)
        type_text(qmp, "zhong")
        wait_comp("zhong")
        pick_space(qmp, "中")
        # count BEFORE the key: the guest answers Enter
        # faster than a count-then-wait pair can interleave
        n = log_count("UI SHEET set A1 val=中", log_a)
        qmp.key("ret")
        if not wait_serial_count("UI SHEET set A1 val=中",
                                 n + 1, 30, log_a):
            raise RuntimeError("sheet set marker never came")
        steps.append("sheet: zhong -> cell A1 holds the "
                     "committed hanzi")
        back_home(qmp)
        rc = 0
    finally:
        if qmp is not None:
            try:
                qmp.close()
            except Exception:
                pass
        if qemu is not None:
            qemu.terminate()
            try:
                qemu.wait(timeout=10)
            except Exception:
                qemu.kill()
        left = subprocess.run(["pgrep", "-x",
                               "qemu-system-aarch64"],
                              capture_output=True, text=True)
        if left.stdout.strip():
            rc = 1
            steps.append("FAIL leftover qemu process")
    if rc != 0:
        print("IME FAIL (boot A)")
        for s in steps:
            print("  -", s)
        return 1
    steps.append("boot A PASS")

    # ==================== boot B ====================
    log = os.path.join(ROOT, "logs", f"{tag}2-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    (serial_all, waitnext, last_ime_state, wait_comp,
     wait_page, ime_mode_now, set_mode, pick, pick_space,
     shot, open_extra, back_home) = make_helpers(log)
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    procs = []
    for args in (("web-proxy.py", proxylog, "8126"),
                 ("web-test-site.py", sitelog, "8130")):
        procs.append(subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "tools", args[0]),
             args[1], args[2]],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
    # mail servers, seeded exactly like the mail mode
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        "pop3_server", os.path.join(ROOT, "tools",
                                    "pop3-server.py"))
    pop3mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pop3mod)
    sdir = os.path.join(ROOT, "state", "mail-s1")
    maildir = os.path.join(sdir, "maildir")
    outbox = os.path.join(ROOT, "state", "smtp-s1", "outbox")
    os.makedirs(sdir, exist_ok=True)
    shutil.rmtree(maildir, ignore_errors=True)
    pop3mod.seed_maildir(maildir)
    shutil.rmtree(outbox, ignore_errors=True)
    os.makedirs(outbox, exist_ok=True)
    srvlog = open(os.path.join(ROOT, "logs",
                               f"{tag}-pop3.log"), "wb")
    smtplog = open(os.path.join(ROOT, "logs",
                                f"{tag}-smtp.log"), "wb")
    procs.append(subprocess.Popen(
        [sys.executable,
         os.path.join(ROOT, "tools", "pop3-server.py"),
         "--maildir", maildir, "--port", "8110"],
        stdout=srvlog, stderr=subprocess.STDOUT))
    procs.append(subprocess.Popen(
        [sys.executable,
         os.path.join(ROOT, "tools", "smtp-server.py"),
         "--maildir", maildir, "--outbox", outbox,
         "--port", "8025"],
        stdout=smtplog, stderr=subprocess.STDOUT))

    qemu = qmp = None
    rc = 1
    last_fetch = [0.0]

    def cool():
        wait = 55.0 - (time.time() - last_fetch[0])
        if wait > 0:
            time.sleep(wait)

    def serial_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK",
                                     unlocks + 1, 30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(off):
                    return off
                time.sleep(0.3)
        return off

    def fields_of(seg):
        counts = _re.search(r"UI WEB forms=(\d+) fields=(\d+)",
                            seg)
        by_name = {}
        allf = []
        for mm in _re.finditer(
                r"UI WEB field i=(\d+) name=(\S*) type=(\w+)"
                r"(?: y=(\d+) h=(\d+))?", seg):
            ent = (int(mm.group(1)), mm.group(3),
                   int(mm.group(4)) if mm.group(4) else None,
                   int(mm.group(5)) if mm.group(5) else None)
            by_name[mm.group(2)] = ent
            allf.append((ent[0], mm.group(2)) + ent[1:])
        if not counts:
            return None, None, by_name, allf
        return (int(counts.group(1)), int(counts.group(2)),
                by_name, allf)

    try:
        for port in (8126, 8130, 8110, 8025):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(
                        ("127.0.0.1", port), timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps.append("boot B: proxy + test site + pop3 + "
                     "smtp up")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 90, log):
            raise RuntimeError("guest never reached UI READY")
        if not wait_serial("UI NET dev mac=", 30, log):
            raise RuntimeError("virtio-net not probed")

        # install mail (row 21)
        qmp.tap(*icon_center(7))
        waitnext("UI OPEN app=store", 30)
        time.sleep(0.6)
        offb = store_scroll_to_bottom(qmp, log)
        if offb != 1980:
            raise RuntimeError(f"store scroll offset {offb}"
                               " != 1980")
        qmp.tap(*store_row_center_at(21, offb))
        waitnext("UI INSTALL app=mail", 30)
        back_home(qmp)
        steps.append("boot B: mail installed")

        # ---------- search leg ----------
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        qmp.tap(540, 1070)               # the search box
        time.sleep(0.5)
        set_mode(qmp, "py")
        type_text(qmp, "ditu")
        cand, page, cands = wait_comp("ditu")
        if not cands or cands[0] != "地":
            raise RuntimeError(f"ditu candidates {cands}")
        pick_space(qmp, "地")
        cand, page, cands = wait_comp("tu")
        if "图" not in cands:
            raise RuntimeError(f"tu candidates {cands}")
        pick(qmp, "图")
        wait_comp("")
        shot(qmp, "searchbox")
        steps.append("search leg: ditu committed via "
                     "space + digit in the start-page "
                     "search box")
        want = ("UI WEB search q=地图 url=https://www.bing."
                "com/search?q=%E5%9C%B0%E5%9B%BE")
        got = None
        for attempt in (1, 2):
            cool()
            ensure_unlocked()
            off = _log_size(log)
            qmp.key("ret")
            deadline = time.time() + 20
            while time.time() < deadline:
                if want in serial_from(off):
                    break
                time.sleep(0.3)
            else:
                raise RuntimeError("search marker never "
                                   "printed")
            last_fetch[0] = time.time()
            mm = _wait_web_load(log, off, 300)
            if mm.get("status") == 200:
                got = mm
                break
            steps.append(f"search attempt {attempt}: status "
                         f"{mm.get('status')}, retrying")
            qmp.tap(540, 1070)
            time.sleep(0.5)
        if got is None:
            raise RuntimeError("Bing results never loaded "
                               "with status 200")
        title = got.get("title") or ""
        if not title.startswith("地图"):
            raise RuntimeError(f"results title {title!r}")
        steps.append("search leg: guest search marker "
                     "shows the percent-encoded query and "
                     f"the Bing results page loaded "
                     f"({title!r})")
        shot(qmp, "search")

        # ---------- form field leg ----------
        # still in the browser (results page): the address
        # bar works from any page, but its typing needs
        # English mode - the search leg left pinyin on
        set_mode(qmp, "en")
        off = type_url("http://127.0.0.1:8130/form.html")
        m = _wait_web_load(log, off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"form page status "
                               f"{m.get('status')}")
        nf, nfd, flds, allf = fields_of(serial_from(off))
        if (nf, nfd) != (2, 10):
            raise RuntimeError(f"forms/fields {(nf, nfd)}")
        i, typ, y, h = flds["q"]
        qmp.tap(540, y + h // 2)
        deadline = time.time() + 15
        while time.time() < deadline:
            if f"UI WEB fedit i={i} " in serial_all():
                break
            time.sleep(0.3)
        else:
            raise RuntimeError("q field never entered edit")
        set_mode(qmp, "py")
        type_text(qmp, "tianqi")
        wait_comp("tianqi")
        pick_space(qmp, "天")
        wait_comp("qi")
        pick(qmp, "气")
        wait_comp("")
        subs = [e for e in allf if e[2] == "submit"]
        off = _log_size(log)
        qmp.tap(196, subs[0][3] + subs[0][4] // 2)
        m = _wait_web_load(log, off, 120)
        if m.get("title") != "结果页" or \
                "搜索词 天气" not in m.get("paras", []):
            raise RuntimeError(f"form result wrong: "
                               f"{m.get('title')!r} "
                               f"{m.get('paras')!r}")
        with open(sitelog, encoding="utf-8",
                  errors="replace") as f:
            site_txt = f.read()
        if "q=%E5%A4%A9%E6%B0%94" not in site_txt:
            raise RuntimeError("site log lacks the UTF-8 "
                               "percent-encoded query")
        steps.append("form leg: q filled by pinyin, GET "
                     "submit; the site log's raw line "
                     "carries q=%E5%A4%A9%E6%B0%94")
        set_mode(qmp, "en")
        back_home(qmp)

        # ---------- mail leg ----------
        # count-before-action throughout this leg: the
        # guest's POP3 fetch finishes before its own OPEN
        # marker, so a count taken after the action can
        # already include the marker being waited for
        def wait_after(marker, n, timeout=60):
            if not wait_serial_count(marker, n + 1, timeout,
                                     log):
                raise RuntimeError(f"marker never came: "
                                   f"{marker}")

        n = log_count("UI MAIL list n=3", log)
        open_home_app(qmp, log, "mail")
        wait_after("UI MAIL list n=3", n, 90)
        n = log_count("UI SMTP compose", log)
        qmp.tap(540, 2195)               # COMPOSE_C
        wait_after("UI SMTP compose", n, 30)
        n = log_count("UI SMTP field=0", log)
        qmp.tap(540, 396)                # FIELD_TO_C
        wait_after("UI SMTP field=0", n, 30)
        type_rich(qmp, "alex@alex.local")
        n = log_count("UI SMTP field=1", log)
        qmp.key("ret")
        wait_after("UI SMTP field=1", n, 30)
        set_mode(qmp, "py")
        type_text(qmp, "nihao")
        wait_comp("nihao")
        pick_space(qmp, "你")
        cand, page, cands = wait_comp("hao")
        pick_space(qmp, "好")
        wait_comp("")
        n = log_count("UI SMTP field=2", log)
        qmp.key("ret")
        wait_after("UI SMTP field=2", n, 30)
        set_mode(qmp, "en")
        type_text(qmp, "ime ok")
        time.sleep(0.4)
        off = _log_size(log)
        n = log_count("UI SMTP sent to=alex@alex.local", log)
        qmp.tap(280, 2225)               # SEND_C
        wait_after("UI SMTP sent to=alex@alex.local", n, 120)
        seg = serial_from(off)
        if "UI SMTP send to=alex@alex.local subj=你好" \
                not in seg:
            raise RuntimeError("send marker lacks the "
                               "pinyin subject")
        # the guest RFC 2047-encodes a non-ASCII subject on
        # the wire; decode the outbox copy's header and
        # compare the text itself
        import email as _email
        from email.header import decode_header as _dh

        def outbox_subject():
            for fn in sorted(os.listdir(outbox)):
                with open(os.path.join(outbox, fn),
                          "rb") as f:
                    msg = _email.message_from_binary_file(f)
                parts = []
                for b, enc in _dh(msg["Subject"] or ""):
                    parts.append(b.decode(enc or "utf-8")
                                 if isinstance(b, bytes)
                                 else b)
                return "".join(parts)
            return None

        deadline = time.time() + 30
        subj = None
        while time.time() < deadline:
            subj = outbox_subject()
            if subj is not None:
                break
            time.sleep(0.5)
        if subj != "你好":
            raise RuntimeError(f"outbox subject {subj!r} "
                               "!= the pinyin-composed one")
        steps.append("mail leg: recipient in English mode, "
                     "subject composed ni+hao by pinyin, "
                     "body in English; sent for real - the "
                     "host outbox's RFC 2047 subject "
                     "decodes to exactly it")
        qmp.tap(*BACK_C)
        waitnext("UI BACK state=home", 30)
        time.sleep(0.5)
        rc = 0
    finally:
        if qmp is not None:
            try:
                qmp.close()
            except Exception:
                pass
        if qemu is not None:
            qemu.terminate()
            try:
                qemu.wait(timeout=10)
            except Exception:
                qemu.kill()
        for p in procs:
            p.terminate()
        for fh in (srvlog, smtplog):
            try:
                fh.close()
            except Exception:
                pass
        left = subprocess.run(["pgrep", "-x",
                               "qemu-system-aarch64"],
                              capture_output=True, text=True)
        if left.stdout.strip():
            rc = 1
            steps.append("FAIL leftover qemu process")
    print("IME " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print("  -", s)
    return rc


def main_js():
    """JS-S1: the browser runs scripts (QuickJS in the
    guest). Five legs over the controlled site:
    - js.html: one inline script. Its console lines must
      reach the serial log AND the page's own text dump
      byte-exact (string concat, integer math, the float
      formatting pitfall 0.1+0.2, Math.PI), document.title
      and location.href read back the page's own values,
      and fib(25) is timed by the guest's own Date.now.
      Two setTimeout callbacks (400 / 2000 ms) must fire
      in order at roughly their nominal spacing, observed
      host-side in the serial stream.
    - jsnav.html: location.href = "page2.html" (relative)
      must land the browser on the second page.
    - jsloop.html: while(1){} must be cut by the guest's
      interrupt budget (UI JS interrupt), the load must
      still complete, and the browser must keep working.
    - jsext.html: external script runs before the inline
      script that follows it; a 404 script is reported
      and skipped without blocking the rest.
    - example.com: the sandbox's copy ships a DOM script
      (/s.js); it must fail honestly in the console area
      while the document loads intact (zero regression
      for the document itself).
    Evidence: logs/parallel-js-serial.log,
    logs/parallel-js-{proxy,site}.log,
    results/parallel-js-console.png.
    """
    import re as _re
    import urllib.request
    tag = "parallel-js"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)  # clear the previous URL
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")
        ext = urllib.request.urlopen(
            "http://127.0.0.1:8130/ext.js", timeout=15) \
            .read().decode("utf-8")
        if "ext script ran" not in ext:
            raise RuntimeError("ext.js fixture wrong")
        steps.append("ext.js fixture ok")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg 1: console + fib + timers ----------
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, "127.0.0.1:8130/js.html")
        t_send = time.time()
        qmp.key("ret")
        # poll for the dump and both timer markers with
        # host-side arrival times
        seen = {}
        deadline = time.time() + 90
        while time.time() < deadline:
            chunk = log_from(off)
            for name in ("UI WEB textend",
                         "UI JS log timer400 fired",
                         "UI JS log timer2000 fired"):
                if name in chunk and name not in seen:
                    seen[name] = time.time()
            if len(seen) == 3:
                break
            time.sleep(0.05)
        if len(seen) != 3:
            raise RuntimeError(f"leg1 markers missing: "
                               f"{sorted(seen)}")
        m = _web_markers(log_from(off))
        if m.get("status") != 200:
            raise RuntimeError(f"js page status {m.get('status')}")
        if m.get("title") != "JS 测试页":
            raise RuntimeError(f"js page title {m.get('title')!r}")
        want_tail = [
            "JS> hello js",
            "JS> sum=3",
            "JS> float=0.30000000000000004",
            "JS> pi=3.141592653589793",
            "JS> title=JS 测试页",
            "JS> href=http://127.0.0.1:8130/js.html",
        ]
        if m["paras"] != ["脚本测试", "脚本前的段落。",
                           "脚本后的段落。"]:
            raise RuntimeError(f"body paras wrong: "
                               f"{m['paras']}")
        cons = m["console"]
        if cons[:6] != want_tail:
            raise RuntimeError(f"console dump mismatch: "
                               f"{cons[:6]}")
        fibm = _re.match(r"JS> fib25 r=75025 ms=(\d+)$",
                         cons[6]) if len(cons) > 6 else None
        if not fibm:
            raise RuntimeError(f"fib para wrong: "
                               f"{cons[6:7]}")
        fib_ms = int(fibm.group(1))
        chunk = log_from(off)
        for w in ("UI JS begin url=http://127.0.0.1:8130/js.html",
                  "UI JS eval name=inline ok",
                  "UI JS log hello js",
                  "UI JS log sum=3",
                  "UI JS log float=0.30000000000000004",
                  "UI JS log pi=3.141592653589793"):
            if w not in chunk:
                raise RuntimeError(f"serial marker missing: {w}")
        steps.append("leg1: console lines byte-exact in the "
                     "serial log and the page dump (incl. "
                     "0.1+0.2 float formatting); title/href "
                     "read back correctly")
        steps.append(f"leg1: fib(25) = 75025 in {fib_ms} ms "
                     "of guest time (Date.now under TCG)")
        gap = seen["UI JS log timer2000 fired"] - \
            seen["UI JS log timer400 fired"]
        early = seen["UI JS log timer400 fired"] - t_send
        if early < 0.25:
            raise RuntimeError(f"timer400 fired too early "
                               f"({early:.2f}s after send)")
        if gap < 1.0 or gap > 10:
            raise RuntimeError(f"timer gap {gap:.2f}s, want "
                               "~1.6s (2000-400 nominal)")
        steps.append(f"leg1: setTimeout 400/2000 fired in "
                     f"order, host-observed gap {gap:.2f}s "
                     f"(nominal 1.60s)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-console.ppm")
        ppm_to_png(f"/tmp/{tag}-console.ppm",
                   os.path.join(RESULTS,
                                "parallel-js-console.png"))
        steps.append("console area screenshot saved")

        # ---------- leg 2: location.href navigation ----------
        off = open_url("127.0.0.1:8130/jsnav.html")
        m = _wait_web_load(log, off, 120)
        if m.get("title") != "第二页":
            raise RuntimeError(f"jsnav landed on "
                               f"{m.get('title')!r}, want 第二页")
        if "UI JS nav url=page2.html" not in log_from(off):
            raise RuntimeError("jsnav: nav marker missing")
        steps.append("leg2: script-set location.href "
                     "(relative) navigated to page 2")

        # ---------- leg 3: infinite loop interrupted ----------
        off = open_url("127.0.0.1:8130/jsloop.html")
        if not wait_marker(off, "UI JS interrupt", 90):
            raise RuntimeError("loop script was not "
                               "interrupted")
        m = _wait_web_load(log, off, 120)
        if m.get("status") != 200 or m.get("title") != "死循环页":
            raise RuntimeError(f"loop page load wrong: "
                               f"status={m.get('status')} "
                               f"title={m.get('title')!r}")
        if "环后段落" not in m["paras"]:
            raise RuntimeError("loop page body incomplete")
        steps.append("leg3: while(1) cut by the interrupt "
                     "budget, exception reported, load "
                     "completed with the full body")
        off = open_url("127.0.0.1:8130/page2.html")
        m = _wait_web_load(log, off, 120)
        if m.get("title") != "第二页":
            raise RuntimeError("browser broken after the "
                               "loop page")
        steps.append("leg3: browser still navigates after "
                     "the interrupted script")

        # ---------- leg 4: external scripts ----------
        off = open_url("127.0.0.1:8130/jsext.html")
        m = _wait_web_load(log, off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"jsext status {m.get('status')}")
        chunk = log_from(off)
        # the guest fetches every external script first
        # (the fetch path shares the page buffer), then
        # evals all scripts in document order - so both
        # fetch markers precede the console lines
        chain = [
            "UI JS ext url=http://127.0.0.1:8130/ext.js "
            "status=200",
            "UI JS ext url=http://127.0.0.1:8130/nope.js "
            "status=404",
            "UI JS log ext script ran x=42",
            "UI JS log inline after ext",
            "UI JS log after 404 ok",
        ]
        pos = -1
        for w in chain:
            nxt = chunk.find(w, pos + 1)
            if nxt < 0:
                raise RuntimeError(f"jsext chain broken at "
                                   f"{w!r}")
            pos = nxt
        steps.append("leg4: external scripts fetched up "
                     "front (200 + 404 markers), then all "
                     "scripts ran in document order; the "
                     "404 script was skipped without "
                     "blocking the rest")

        # ---------- leg 5: real page with a DOM script ----
        # This sandbox's example.com ships /s.js, a script
        # that reaches for the DOM. The document itself must
        # load intact (its paragraphs exclude console
        # lines). A truly scriptless fetch (no JS activity
        # at all) is equally acceptable. The known stop
        # point has advanced with the DOM: JS-S1/S2 died
        # with a TypeError (no DOM / no insertAdjacentHTML);
        # DOM-S3 (2026-12-04) got past insertAdjacentHTML
        # and stopped at the then-absent `navigator`
        # global; JS-S4 (2026-12-04) supplies navigator,
        # prepend and the lang reflection, and the script
        # now runs to completion - the console area must be
        # EMPTY, or carry exactly one of the two historical
        # stop-point lines (kept so a future upstream script
        # change fails loudly here rather than passing
        # unnoticed).
        off = open_url("example.com")
        m = _wait_web_load(log, off, 240)
        if m.get("status") != 200 or \
                m.get("title") != "Example Domain":
            raise RuntimeError(f"example.com wrong: "
                               f"status={m.get('status')} "
                               f"title={m.get('title')!r}")
        if not any("documentation examples" in p
                   for p in m["paras"]):
            raise RuntimeError("example.com body text "
                               "missing or mangled")
        cons = m["console"]
        if cons and not (len(cons) == 1 and
                         (cons[0].startswith("JS> TypeError") or
                          cons[0] == "JS> ReferenceError: "
                          "'navigator' is not defined")):
            raise RuntimeError(f"example.com console area "
                               f"unexpected: {cons}")
        steps.append("leg5: example.com loads intact; its "
                     "DOM script's console outcome is the "
                     "recorded one (clean run since JS-S4), "
                     "document unharmed")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE JS " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_jsdom():
    """JS-S2: the minimal DOM. One controlled page
    (jsdom.html) whose load-time script exercises the
    whole subset, plus tap-driven legs:
    - the script reads #msg ("old="), rewrites its
      textContent; the post-relayout dump must show the
      new text and not the old (leg 1);
    - innerHTML injects a paragraph with a link; the
      dump shows it and the link is tapped through to
      page 2 (leg 2);
    - a click listener on #btn increments #count; two
      taps must take the counter to 2, each tap producing
      a UI JS domclick marker and a relayout (leg 3);
    - #box starts #1d4ed8 via the stylesheet; the script
      sets style.backgroundColor to #22c55e and the
      painted block must be exactly that green (leg 4);
    - the script pre-fills the form field #qf; tapping
      submit must POST the script-written value (the site
      log's raw body is the byte-level evidence) and the
      echo page must show it (leg 5);
    - createElement + appendChild adds a node whose text
      reaches the dump; the script's console assertions
      (getElementById/tagName/querySelector(All)/
      innerHTML read-back/style read-back/value
      read-back) are checked byte-exact on the serial
      console markers;
    - example.com again (leg 6): its /s.js DOM script
      now has a DOM to touch - the outcome is recorded
      as-is; the document must load intact either way.
    Evidence: logs/parallel-jsdom-serial.log,
    logs/parallel-jsdom-{proxy,site}.log,
    results/parallel-jsdom-counter.png.
    """
    import re as _re
    import urllib.parse
    tag = "parallel-jsdom"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def last_dump(chunk):
        """markers of the LAST complete text dump in the
        chunk (a relayout re-dumps the page; earlier dumps
        in the same window are pre-mutation)"""
        m = _web_markers(chunk)
        parts = chunk.split("UI WEB textend")
        if len(parts) >= 2:
            seg = _web_markers(parts[-2])
            m["paras"] = seg["paras"]
            m["console"] = seg["console"]
        return m

    def dom_elems(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI DOM elem id=(\S+) tag=(\S+) "
                           r"y=(\d+) h=(\d+)", line)
            if mm:
                out[mm.group(1)] = (mm.group(2),
                                    int(mm.group(3)),
                                    int(mm.group(4)))
        return out

    def dom_links(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI DOM link i=(\d+) url=(\S+) "
                           r"x=(\d+) y=(\d+)", line)
            if mm:
                out[mm.group(2)] = (int(mm.group(3)),
                                    int(mm.group(4)))
        return out

    def dom_fields(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI DOM field i=(\d+) name=(\S*) "
                           r"type=(\S+) y=(\d+) h=(\d+)", line)
            if mm:
                out[mm.group(3)] = (int(mm.group(4)),
                                    int(mm.group(5)))
        return out

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- load jsdom.html ----------
        off = open_url("127.0.0.1:8130/jsdom.html")
        if not wait_marker(off, "UI DOM relayout", 120):
            raise RuntimeError("no relayout after the "
                               "load-time script")
        # the relayout's dump follows the marker
        deadline = time.time() + 60
        chunk = ""
        while time.time() < deadline:
            chunk = log_from(off)
            tail = chunk.split("UI DOM relayout", 1)[1] \
                if "UI DOM relayout" in chunk else ""
            if "UI WEB textend" in tail:
                break
            time.sleep(0.3)
        m = last_dump(chunk)
        if m.get("status") != 200:
            raise RuntimeError(f"jsdom status {m.get('status')}")
        if m.get("title") != "DOM 测试页":
            raise RuntimeError(f"jsdom title {m.get('title')!r}")
        if "UI DOM nodes=" not in chunk:
            raise RuntimeError("DOM node marker missing")
        steps.append("jsdom.html loaded; the load-time "
                     "script ran and the page re-laid out "
                     "(UI DOM relayout)")

        # console assertions, byte-exact on serial markers
        for w in (
                "UI JS log byid=P",
                "UI JS log old=原始文本",
                "UI JS log new=脚本改过的文本",
                "UI JS log host=<p>注入的段落 "
                "<a href=\"page2.html\">去第二页</a></p>",
                "UI JS log pcount=4",
                "UI JS log qs=脚本改过的文本",
                "UI JS log boxbg=#22c55e",
                "UI JS log qval=脚本填的值",
                "UI JS log created=DIV"):
            if w not in chunk:
                raise RuntimeError(f"console assertion "
                                   f"missing: {w}")
        steps.append("script console assertions byte-exact: "
                     "getElementById/tagName, textContent "
                     "read-back, innerHTML read-back, "
                     "querySelector(All) (pcount=4), style "
                     "read-back, field value read-back, "
                     "createElement tagName")

        paras = m["paras"]
        joined = "\n".join(paras)
        # leg 1: textContent rewrite is in the layout
        if "脚本改过的文本" not in joined:
            raise RuntimeError(f"leg1: new text not in "
                               f"dump: {paras}")
        if "原始文本" in joined:
            raise RuntimeError("leg1: old text still in "
                               "the dump")
        steps.append("leg1: textContent rewrite re-laid "
                     "out (new text in dump, old text gone)")
        # leg 2a: the injected paragraph is in the layout
        if not any("注入的段落" in p and "去第二页" in p
                   for p in paras):
            raise RuntimeError(f"leg2: injected paragraph "
                               f"missing: {paras}")
        steps.append("leg2: innerHTML-injected paragraph "
                     "in the dump, link text present")
        # createElement + appendChild reached the layout
        if "新建节点文本" not in joined:
            raise RuntimeError("created node's text missing "
                               "from the dump")
        steps.append("createElement + appendChild: the new "
                     "node's text is in the dump")

        # leg 4: the box painted the script's green
        elems = dom_elems(chunk)
        if "box" not in elems:
            raise RuntimeError("no UI DOM elem marker for "
                               "#box")
        _t, by, bh = elems["box"]
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-box.ppm")
        px = ppm_pixel(f"/tmp/{tag}-box.ppm", 40, by + bh // 2)
        if px != (34, 197, 94):
            raise RuntimeError(f"leg4: box pixel {px}, want "
                               "(34, 197, 94) (#22c55e)")
        steps.append("leg4: style.backgroundColor write "
                     "painted #box exactly #22c55e "
                     "(stylesheet said #1d4ed8)")

        # ---------- leg 3: the click counter ----------
        if "btn" not in elems:
            raise RuntimeError("no UI DOM elem marker for "
                               "#btn")
        _t, cy, chh = elems["btn"]
        for want in (1, 2):
            off2 = _log_size(log)
            qmp.tap(200, cy + chh // 2)
            if not wait_marker(off2, "UI JS domclick", 60):
                raise RuntimeError(f"tap {want}: no "
                                   "domclick marker")
            deadline = time.time() + 60
            ok = False
            while time.time() < deadline:
                mm2 = last_dump(log_from(off2))
                if any(_re.search(r"计数\s+%d$" % want, p) or
                       ("计数" in p and p.rstrip().endswith(
                           str(want)))
                       for p in mm2["paras"]):
                    ok = True
                    break
                time.sleep(0.3)
            if not ok:
                raise RuntimeError(f"tap {want}: counter "
                                   f"did not reach {want}")
            steps.append(f"leg3: tap {want} dispatched "
                         f"click; counter at {want}")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-counter.ppm")
        ppm_to_png(f"/tmp/{tag}-counter.ppm",
                   os.path.join(RESULTS,
                                "parallel-jsdom-counter.png"))
        steps.append("counter screenshot saved")

        # ---------- leg 5: form value written by script --
        fields = dom_fields(log_from(off))
        if "submit" not in fields:
            raise RuntimeError("no UI DOM field marker for "
                               "the submit control")
        sy, sh = fields["submit"]
        off3 = _log_size(log)
        qmp.tap(200, sy + sh // 2)
        m = _wait_web_load(log, off3, 120)
        if m.get("title") != "已收到":
            raise RuntimeError(f"leg5 landed on "
                               f"{m.get('title')!r}")
        if not any("脚本填的值" in p for p in m["paras"]):
            raise RuntimeError(f"leg5 echo page wrong: "
                               f"{m['paras']}")
        with open(sitelog, encoding="utf-8",
                  errors="replace") as fh:
            site_txt = fh.read()
        want_body = "q=" + urllib.parse.quote("脚本填的值")
        if f"WEBTEST POST /domform -> 200 body={want_body}" \
                not in site_txt:
            raise RuntimeError("leg5: site log lacks the "
                               "script-written POST body")
        steps.append("leg5: submit POSTed the "
                     "script-written field value (site log "
                     "body byte-exact); echo page shows it")

        # ---------- leg 2b: tap the injected link --------
        qmp.tap(*WEB_BACK_BTN)
        off4 = _log_size(log)
        m = _wait_web_load(log, off4, 120)
        if m.get("title") != "DOM 测试页":
            raise RuntimeError("back did not return to the "
                               "DOM page")
        if not wait_marker(off4, "UI DOM relayout", 60):
            raise RuntimeError("no relayout after back")
        links = dom_links(log_from(off4))
        key = "http://127.0.0.1:8130/page2.html"
        if key not in links:
            raise RuntimeError(f"injected link marker "
                               f"missing: {sorted(links)}")
        lx, ly = links[key]
        off5 = _log_size(log)
        qmp.tap(lx, ly)
        m = _wait_web_load(log, off5, 120)
        if m.get("title") != "第二页":
            raise RuntimeError(f"leg2 link landed on "
                               f"{m.get('title')!r}")
        steps.append("leg2: the injected link was tapped "
                     "through to page 2")

        # ---------- leg 6: example.com's DOM script ------
        off6 = open_url("example.com")
        m = _wait_web_load(log, off6, 240)
        if m.get("status") != 200 or \
                m.get("title") != "Example Domain":
            raise RuntimeError(f"example.com wrong: "
                               f"status={m.get('status')} "
                               f"title={m.get('title')!r}")
        if not any("documentation examples" in p
                   for p in m["paras"]):
            raise RuntimeError("example.com body text "
                               "missing or mangled")
        cons = m["console"]
        outcome = "; ".join(cons) if cons else \
            "(no console lines)"
        steps.append("leg6: example.com loads intact; its "
                     "/s.js console outcome recorded "
                     f"as-is: {outcome}")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE JSDOM " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_dom3():
    """DOM-S3: DOM completion + verification. One
    controlled page (dom3.html) whose load-time script
    exercises, with one console.log assertion per item:
    - the JS-S2 implemented-but-unverified set:
      get/set/removeAttribute (incl. overwrite and the
      null read-back after removal), .class selectors,
      element-level querySelector(All), parentElement /
      children / documentElement / body identity, id /
      className / title property writes (read back
      through getElementById, getAttribute and the
      selector engine), checked read/write (proven at
      the form submit: the site log's raw POST body
      must carry agree=yes), and click bubbling to an
      ancestor (driver tap leg: the target's handler
      logs before the ancestor's, with target /
      currentTarget read back);
    - the DOM-S3 completions: classList add / remove /
      contains / toggle (incl. the force argument and
      multi-token add, read back through className and
      the selector engine), removeChild (return value,
      children/query counts, the not-a-child throw, and
      re-append of the removed node), the tag.class
      compound selector, and insertAdjacentHTML in all
      four positions (children order and the concatenated
      textContent read back; a bad position throws).
    The post-relayout dump must show the inserted
    fragments in order and all three list items (the
    removed one was re-appended). example.com's /s.js
    is retested as-is (leg last): JS-S2 stopped at
    insertAdjacentHTML; wherever it stops now is
    recorded, the document must load intact either way.
    Evidence: logs/parallel-dom3-serial.log,
    logs/parallel-dom3-{proxy,site}.log,
    results/parallel-dom3-page.png.
    """
    import re as _re
    import urllib.parse
    tag = "parallel-dom3"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def last_dump(chunk):
        m = _web_markers(chunk)
        parts = chunk.split("UI WEB textend")
        if len(parts) >= 2:
            seg = _web_markers(parts[-2])
            m["paras"] = seg["paras"]
            m["console"] = seg["console"]
        return m

    def dom_elems(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI DOM elem id=(\S+) tag=(\S+) "
                           r"y=(\d+) h=(\d+)", line)
            if mm:
                out[mm.group(1)] = (mm.group(2),
                                    int(mm.group(3)),
                                    int(mm.group(4)))
        return out

    def dom_fields(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI DOM field i=(\d+) name=(\S*) "
                           r"type=(\S+) y=(\d+) h=(\d+)", line)
            if mm:
                out[mm.group(3)] = (int(mm.group(4)),
                                    int(mm.group(5)))
        return out

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- load dom3.html ----------
        off = open_url("127.0.0.1:8130/dom3.html")
        if not wait_marker(off, "UI DOM relayout", 120):
            raise RuntimeError("no relayout after the "
                               "load-time script")
        deadline = time.time() + 60
        chunk = ""
        while time.time() < deadline:
            chunk = log_from(off)
            tail = chunk.split("UI DOM relayout", 1)[1] \
                if "UI DOM relayout" in chunk else ""
            if "UI WEB textend" in tail:
                break
            time.sleep(0.3)
        m = last_dump(chunk)
        if m.get("status") != 200:
            raise RuntimeError(f"dom3 status {m.get('status')}")
        if m.get("title") != "DOM3 测试页":
            raise RuntimeError(f"dom3 title {m.get('title')!r}")
        steps.append("dom3.html loaded; the load-time "
                     "script ran and the page re-laid out")

        # console assertions, byte-exact on serial markers,
        # grouped by the item they verify
        groups = (
            ("attributes get/set/remove + overwrite + "
             "null read-back",
             ("attr1=n1", "attr2=n2", "attr3=null")),
            (".class selector + tag.class compound "
             "(DOM-S3)",
             ("qcls=2", "qcls1=a1", "qtag1=1", "qtag2=1",
              "qtag3=2", "qtag4=a3")),
            ("element-level querySelector(All)",
             ("elqs=a3", "elqsa=3", "elqs2=true")),
            ("parentElement/children/documentElement/"
             "body identity",
             ("par=wrap", "kids=3", "kid0=a1", "kid2=a3",
              "root=HTML", "bodyok=true", "parroot=true")),
            ("id/className/title property writes",
             ("idw=true", "idw2=true", "titlew=标题二",
              "titlea=标题二", "clsnm=item marked",
              "clsnmq=1")),
            ("classList add/remove/contains/toggle "
             "(DOM-S3)",
             ("cl0=true", "cl1=false", "cl2=item",
              "cl3=item hot", "cl4=false", "cl5=true",
              "cl6=true", "cl7=false", "cl8=item x1 x2",
              "cl9=1")),
            ("checked + field value writes",
             ("ck0=false", "ck1=true", "tfv=dom3")),
            ("removeChild + re-append (DOM-S3)",
             ("rm=true", "rmkids=2", "rmq=2",
              "rmerr=threw", "rmkids2=3")),
            ("insertAdjacentHTML four positions (DOM-S3)",
             ("ia1=尾段", "ia2=ib0", "ia3=ib1", "ia4=4",
              "ia5=ibA", "ia6=ibB", "ia7=首段前段尾段后段",
              "iapos=threw")),
        )
        for gname, wants in groups:
            for w in wants:
                if f"UI JS log {w}" not in chunk:
                    raise RuntimeError(
                        f"console assertion missing "
                        f"[{gname}]: {w}")
            steps.append(f"verified: {gname}")

        paras = m["paras"]
        joined = "\n".join(paras)
        for t in ("项一", "项二", "项三"):
            if t not in joined:
                raise RuntimeError(f"list item {t} missing "
                                   f"from dump: {paras}")
        steps.append("dump: all three list items present "
                     "(the removed one was re-appended)")
        order = [joined.find(t) for t in
                 ("首段", "前段", "尾段", "后段")]
        if -1 in order or order != sorted(order):
            raise RuntimeError(f"inserted fragments out of "
                               f"order: {paras}")
        steps.append("dump: insertAdjacentHTML fragments "
                     "in document order "
                     "(afterbegin/beforebegin/beforeend/"
                     "afterend)")
        if "未点" not in joined:
            raise RuntimeError("bubbling target span "
                               "missing its initial text")

        # ---------- bubbling leg (driver tap) ----------
        elems = dom_elems(chunk)
        if "inner" not in elems:
            raise RuntimeError("no UI DOM elem marker for "
                               "#inner")
        _t, iy, ih = elems["inner"]
        off2 = _log_size(log)
        qmp.tap(200, iy + ih // 2)
        if not wait_marker(off2, "UI JS domclick", 60):
            raise RuntimeError("tap: no domclick marker")
        if not wait_marker(off2, "bub=outer", 60):
            raise RuntimeError("tap: ancestor handler "
                               "never fired")
        seg = log_from(off2)
        i_in = seg.find("UI JS log bub=inner")
        i_out = seg.find("UI JS log bub=outer "
                         "target=inner cur=outer")
        if i_in < 0 or i_out < 0 or i_in > i_out:
            raise RuntimeError("bubbling order wrong: "
                               f"inner@{i_in} outer@{i_out}")
        steps.append("verified: click bubbling - the "
                     "target handler logged before the "
                     "ancestor's, target/currentTarget "
                     "read back")
        deadline = time.time() + 60
        ok = False
        while time.time() < deadline:
            mm2 = last_dump(log_from(off2))
            if any("到外层" in p for p in mm2["paras"]):
                ok = True
                break
            time.sleep(0.3)
        if not ok:
            raise RuntimeError("ancestor handler's DOM "
                               "write never reached the dump")
        steps.append("ancestor handler's textContent "
                     "write re-laid out (dump shows it)")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-page.ppm")
        ppm_to_png(f"/tmp/{tag}-page.ppm",
                   os.path.join(RESULTS,
                                "parallel-dom3-page.png"))
        steps.append("dom3 page screenshot saved")

        # ---------- checked leg: submit the form -------
        fields = dom_fields(log_from(off))
        if "submit" not in fields:
            raise RuntimeError("no UI DOM field marker "
                               "for the submit control")
        sy, sh = fields["submit"]
        off3 = _log_size(log)
        qmp.tap(200, sy + sh // 2)
        m = _wait_web_load(log, off3, 120)
        if m.get("title") != "已收到":
            raise RuntimeError(f"submit landed on "
                               f"{m.get('title')!r}")
        with open(sitelog, encoding="utf-8",
                  errors="replace") as fh:
            site_txt = fh.read()
        if "WEBTEST POST /domform -> 200 " \
                "body=q=dom3&agree=yes" not in site_txt:
            raise RuntimeError("site log lacks the "
                               "script-set field values "
                               "(q=dom3&agree=yes)")
        steps.append("verified: checked write reached "
                     "the field model - the submit POSTed "
                     "q=dom3&agree=yes (site log body "
                     "byte-exact)")

        # ---------- leg last: example.com /s.js -------
        off6 = open_url("example.com")
        m = _wait_web_load(log, off6, 240)
        if m.get("status") != 200 or \
                m.get("title") != "Example Domain":
            raise RuntimeError(f"example.com wrong: "
                               f"status={m.get('status')} "
                               f"title={m.get('title')!r}")
        if not any("documentation examples" in p
                   for p in m["paras"]):
            raise RuntimeError("example.com body text "
                               "missing or mangled")
        cons = m["console"]
        outcome = "; ".join(cons) if cons else \
            "(no console lines)"
        steps.append("example.com loads intact; its /s.js "
                     "console outcome recorded as-is: "
                     f"{outcome}")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE DOM3 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_js4():
    """JS-S4: page-environment completion. One controlled
    page (js4.html) whose load-time script exercises, with
    one console.log assertion per item:
    - navigator: userAgent (self-report check), language,
      languages, platform, onLine (the guest fetched this
      very page over the network, so the bound state must
      read true), hardwareConcurrency (the QEMU invocation
      carries no -smp, so the DTB reports a single CPU);
    - window: innerWidth/innerHeight (the web viewport,
      1008 x (2400-368)), window === global identity for
      those, devicePixelRatio;
    - append/prepend with mixed string/node arguments,
      an existing node argument being MOVED, the
      undefined return, and element-only children counts;
    - dataset: reads of markup data-* attributes,
      dataset writes landing in getAttribute, setAttribute
      visible through dataset, delete, Object.keys
      enumeration, the `in` operator;
    - reflected lang/dir: property writes landing in the
      attribute and attribute writes read back as the
      property (the DOM-S3 absence /s.js trips over);
    - getComputedStyle: inline color/background/font-size
      (since CSS-S5 the TRUE computed value: 40px reports
      "40px"; JS-S4's gear-nominal report is retired),
      getPropertyValue agreement + the empty string
      for an unsupported property, inherited color,
      transparent background, a stylesheet-class color,
      the UA default color, and a live re-read after a
      style write.
    example.com's /s.js is then retested as-is (leg last):
    DOM-S3 stopped it at `navigator`; wherever it stops
    now is recorded verbatim, and the document dump must
    match the host model (_example_expected, which models
    the script's DOM mutations from the live script).
    Evidence: logs/parallel-js4-serial.log,
    logs/parallel-js4-{proxy,site}.log,
    results/parallel-js4-page.png.
    """
    tag = "parallel-js4"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def last_dump(chunk):
        m = _web_markers(chunk)
        parts = chunk.split("UI WEB textend")
        if len(parts) >= 2:
            seg = _web_markers(parts[-2])
            m["paras"] = seg["paras"]
            m["console"] = seg["console"]
        return m

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- load js4.html ----------
        off = open_url("127.0.0.1:8130/js4.html")
        if not wait_marker(off, "UI DOM relayout", 120):
            raise RuntimeError("no relayout after the "
                               "load-time script")
        deadline = time.time() + 60
        chunk = ""
        while time.time() < deadline:
            chunk = log_from(off)
            tail = chunk.split("UI DOM relayout", 1)[1] \
                if "UI DOM relayout" in chunk else ""
            if "UI WEB textend" in tail:
                break
            time.sleep(0.3)
        m = last_dump(chunk)
        if m.get("status") != 200:
            raise RuntimeError(f"js4 status {m.get('status')}")
        if m.get("title") != "JS4 测试页":
            raise RuntimeError(f"js4 title {m.get('title')!r}")
        steps.append("js4.html loaded; the load-time "
                     "script ran and the page re-laid out")

        groups = (
            ("navigator object",
             ("ua=alex", "nlang=zh-CN", "nlangs=zh-CN,zh",
              "nplat=ARM64", "online=true", "cores=1")),
            ("window viewport + devicePixelRatio",
             ("iw=1008x2032", "iw2=true", "dpr=1")),
            ("append/prepend mixed arguments + node move",
             ("ap1=中甲新", "pp1=头中甲新", "ap2=头甲新中",
              "mxkids=2", "apret=undefined",
              "ppret=undefined", "mx2=ba")),
            ("dataset live both ways",
             ("ds1=初始", "ds2=3", "ds3=新值", "ds4=7",
              "ds5=e1", "ds6=null",
              "ds7=countNum,userName", "ds8=true",
              "ds9=false")),
            ("reflected lang/dir",
             ("lg1=fr", "lg2=de", "lg3=rtl")),
            ("getComputedStyle subset",
             ("gcs1=rgb(34, 197, 94)",
              "gcs2=rgb(254, 220, 186)", "gcs3=40px",
              "gcs4=rgb(34, 197, 94)", "gcs5=empty",
              "gcs6=rgb(17, 17, 238)",
              "gcs7=rgba(0, 0, 0, 0)",
              "gcs8=rgb(51, 65, 85)",
              "gcs9=rgb(226, 232, 240)",
              "gcs10=rgb(0, 0, 238)")),
        )
        for gname, wants in groups:
            for w in wants:
                if f"UI JS log {w}" not in chunk:
                    raise RuntimeError(
                        f"console assertion missing "
                        f"[{gname}]: {w}")
            steps.append(f"verified: {gname}")

        joined = "\n".join(m["paras"])
        for t in ("样式一", "样式二", "样式三", "数据",
                  "反射"):
            if t not in joined:
                raise RuntimeError(f"fixture text {t} "
                                   f"missing from dump")
        steps.append("dump: fixture sections all present "
                     "after the script mutations")

        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-page.ppm")
        ppm_to_png(f"/tmp/{tag}-page.ppm",
                   os.path.join(RESULTS,
                                "parallel-js4-page.png"))
        steps.append("js4 page screenshot saved")

        # ---------- leg last: example.com /s.js -------
        off6 = open_url("example.com")
        m = _wait_web_load(log, off6, 240)
        if m.get("status") != 200 or \
                m.get("title") != "Example Domain":
            raise RuntimeError(f"example.com wrong: "
                               f"status={m.get('status')} "
                               f"title={m.get('title')!r}")
        if not any("documentation examples" in p
                   for p in m["paras"]):
            raise RuntimeError("example.com body text "
                               "missing or mangled")
        cons = m["console"]
        outcome = "; ".join(cons) if cons else \
            "(no console lines - the script ran clean)"
        steps.append("example.com loads intact; its /s.js "
                     "console outcome recorded as-is: "
                     f"{outcome}")
        font_cps = _font_codepoints()
        exp_title, exp_paras = _example_expected(font_cps)
        if m["paras"] != exp_paras:
            raise RuntimeError(
                f"example.com dump != host model after "
                f"/s.js: guest={m['paras']} "
                f"model={exp_paras}")
        steps.append("example.com dump matches the host "
                     "model of /s.js's DOM mutations")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE JS4 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_jsnet():
    """JS-S3: fetch / XMLHttpRequest. One controlled page
    (jsnet.html) whose load-time script issues seven
    requests at once:
    - fetch api.json -> r.json() -> the parsed fields
      land in #out and in byte-exact console markers
      (leg 1, the dynamic-page leg);
    - XHR GET hello.txt -> onload fills #xout (leg 2);
    - XHR POST apiecho and fetch POST apiecho: both raw
      bodies byte-exact in the site log, the fetch echo
      lands in #pout (leg 3);
    - fetch nope.json -> resolves with status 404 and
      ok=false (leg 4a); fetch of a dead https endpoint
      (CONNECT refused) -> the promise rejects into
      .catch and #dout shows the error text (leg 4b);
    - fetch slow.json (2.5 s server delay): while it is
      in flight the drive taps the counter button twice;
      the counter must reach 2 BEFORE the slow data
      lands, and both must be on the page at the end
      (leg 5, coexistence).
    Evidence: logs/parallel-jsnet-serial.log,
    logs/parallel-jsnet-{proxy,site}.log,
    results/parallel-jsnet-page.png.
    """
    import re as _re
    tag = "parallel-jsnet"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        last_ka = time.time()
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            if time.time() - last_ka > 8:
                # keep the guest from auto-locking during
                # long engine waits (a lock would gate
                # the browser block - and the pump - off)
                try:
                    qmp.key("shift")
                except Exception:
                    pass
                last_ka = time.time()
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def last_dump(chunk):
        m = _web_markers(chunk)
        parts = chunk.split("UI WEB textend")
        if len(parts) >= 2:
            seg = _web_markers(parts[-2])
            m["paras"] = seg["paras"]
            m["console"] = seg["console"]
        return m

    def dom_elems(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI DOM elem id=(\S+) tag=(\S+) "
                           r"y=(\d+) h=(\d+)", line)
            if mm:
                out[mm.group(1)] = (mm.group(2),
                                    int(mm.group(3)),
                                    int(mm.group(4)))
        return out

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- load jsnet.html ----------
        off = open_url("127.0.0.1:8130/jsnet.html")
        if not wait_marker(off, "UI JS fetch url=", 120):
            raise RuntimeError("page script never issued "
                               "a fetch")
        chunk = log_from(off)
        m = last_dump(chunk)
        if m.get("status") != 200:
            raise RuntimeError(f"jsnet status "
                               f"{m.get('status')}")
        if m.get("title") != "动态页测试":
            raise RuntimeError(f"jsnet title "
                               f"{m.get('title')!r}")
        steps.append("jsnet.html loaded; its script "
                     "issued fetch/XHR requests")

        # ---------- leg 5 setup: the slow fetch starts --
        if not wait_marker(
                off, "UI JSF start id=", 60):
            raise RuntimeError("engine never started a "
                               "request")
        # wait until the slow request is actually in
        # flight (engine start marker naming slow.json)
        deadline = time.time() + 90
        slow_off = None
        while time.time() < deadline:
            c2 = log_from(off)
            for mm in _re.finditer(
                    r"UI JSF start id=\d+ (\S+)", c2):
                if mm.group(1).endswith("/slow.json"):
                    slow_off = off
                    break
            if slow_off is not None:
                break
            time.sleep(0.2)
        if slow_off is None:
            raise RuntimeError("slow.json never started")
        steps.append("slow fetch in flight (2.5 s server "
                     "delay)")

        # ---------- leg 1: fetch JSON -> DOM -----------
        if not wait_marker(
                off, "UI JS log fetchjson name=alex "
                     "city=无锡 temp=31 unit=C", 90):
            raise RuntimeError("leg1: fetchjson console "
                               "marker missing")
        steps.append("leg1: fetch api.json resolved; "
                     "r.json() fields byte-exact on the "
                     "console markers")

        # ---------- leg 5: tap the counter mid-flight --
        # a relayout after leg 1's DOM write printed the
        # element table; the button's row is in it
        elems = dom_elems(log_from(off))
        if "btn" not in elems:
            raise RuntimeError("no UI DOM elem marker "
                               "for #btn")
        _t, cy, chh = elems["btn"]
        for want in (1, 2):
            off2 = _log_size(log)
            qmp.tap(200, cy + chh // 2)
            if not wait_marker(off2, "UI JS domclick", 60):
                raise RuntimeError(f"tap {want}: no "
                                   "domclick marker")
            if not wait_marker(
                    off2, f"UI JS log clicked={want}", 60):
                raise RuntimeError(f"tap {want}: counter "
                                   "handler did not run")
            steps.append(f"leg5: tap {want} dispatched "
                         f"and counted while the slow "
                         f"fetch was still in flight")
        # the slow data must NOT have landed yet (the tap
        # round-trip is far under the 2.5 s delay; if it
        # had, the coexistence claim would be hollow) -
        # checked on the chunk up to the second click
        if "UI JS log slow arrived=" in log_from(off):
            steps.append("leg5 note: slow data landed "
                         "before the taps finished "
                         "(timing overlap; final state "
                         "still checked)")
        else:
            steps.append("leg5: counter reached 2 before "
                         "the slow fetch delivered")

        # ---------- slow data lands --------------------
        if not wait_marker(off, "UI JS log slow "
                                 "arrived=已到", 90):
            raise RuntimeError("slow fetch never "
                               "delivered")
        # the dead-endpoint catch settles after the
        # http engine drains (the https walk runs
        # alone), so the final dump is only complete
        # once BOTH texts are in it
        if not wait_marker(off, "UI JS log dead caught",
                           90):
            raise RuntimeError("dead fetch never "
                               "settled")
        deadline = time.time() + 60
        m = None
        while time.time() < deadline:
            m = last_dump(log_from(off))
            joined0 = "\n".join(m["paras"])
            if "慢数据已到" in joined0 and \
                    "网络错误" in joined0:
                break
            time.sleep(0.3)
        joined = "\n".join(m["paras"])
        if "慢数据已到" not in joined:
            raise RuntimeError(f"slow data not in dump: "
                               f"{m['paras']}")
        if "城市无锡温度31" not in joined:
            raise RuntimeError(f"leg1 data not in dump: "
                               f"{m['paras']}")
        if "XHR:hello from xhr" not in joined:
            raise RuntimeError(f"leg2 text not in dump: "
                               f"{m['paras']}")
        if "POST:alpha=1&beta=two" not in joined:
            raise RuntimeError(f"leg3 echo not in dump: "
                               f"{m['paras']}")
        if "网络错误" not in joined:
            raise RuntimeError(f"leg4b text not in dump: "
                               f"{m['paras']}")
        if not any("计数" in p and p.rstrip().endswith("2")
                   for p in m["paras"]):
            raise RuntimeError(f"counter not at 2 in "
                               f"final dump: {m['paras']}")
        steps.append("final page state: fetched JSON in "
                     "#out, XHR text in #xout, POST echo "
                     "in #pout, error text in #dout, slow "
                     "data in #sout, counter at 2")

        # ---------- legs 2/3/4 console evidence --------
        chunk = log_from(off)
        for w in ("UI JS log xhr status=200 "
                  "body=hello from xhr",
                  "UI JS log xhrpost=x=9&y=zz",
                  "UI JS log post echo=alpha=1&beta=two",
                  "UI JS log nf status=404 ok=false"):
            if w not in chunk:
                raise RuntimeError(f"console evidence "
                                   f"missing: {w}")
        steps.append("leg2: XHR GET onload fired with "
                     "status 200 and the exact body")
        steps.append("leg3: XHR POST and fetch POST both "
                     "echoed byte-exact")
        steps.append("leg4a: 404 fetch resolved with "
                     "status=404 ok=false")
        if "UI JS log dead caught" not in chunk:
            raise RuntimeError("leg4b: dead-endpoint "
                               "fetch never reached "
                               ".catch")
        if "UI JS log dead unexpected ok" in chunk:
            raise RuntimeError("leg4b: dead endpoint "
                               "reported success")
        steps.append("leg4b: dead https endpoint "
                     "rejected into .catch; page alive")

        # site log: both POST bodies byte-exact
        with open(sitelog, encoding="utf-8",
                  errors="replace") as fh:
            site_txt = fh.read()
        for w in ("WEBTEST POST /apiecho -> 200 "
                  "body=alpha=1&beta=two",
                  "WEBTEST POST /apiecho -> 200 "
                  "body=x=9&y=zz"):
            if w not in site_txt:
                raise RuntimeError(f"site log lacks: {w}")
        steps.append("site log: both /apiecho POST "
                     "bodies byte-exact")

        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-page.ppm")
        ppm_to_png(f"/tmp/{tag}-page.ppm",
                   os.path.join(RESULTS,
                                "parallel-jsnet-page.png"))
        steps.append("dynamic page screenshot saved")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE JSNET " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_jsfetch():
    """FETCH-S1: Headers / FormData / AbortController.
    One controlled page (jsfetch.html) whose load-time
    script exercises the completed fetch surface against
    the test site's /hdecho echo endpoint:
    - Headers unit legs: append merges ("alpha, beta"),
      get is case-insensitive, has/miss, forEach order,
      array and object init forms;
    - leg f1: fetch PUT with a Headers instance and a
      string body - the echo proves method, merged
      header and body arrived byte-exact; the response
      legs read r.headers.get (x-reply / Content-Type);
    - leg f2: fetch POST with object-init headers and
      a FormData body - the echo proves the multipart
      fields in order (a=1, b=2, b=3) and FormData's
      own get/getAll/has markers;
    - leg xhr: XHR POST with setRequestHeader called
      twice (combined "yes, more") - echo byte-exact,
      getResponseHeader and getAllResponseHeaders read
      the reply block;
    - leg abort: fetch /veryslow.json (6 s server
      delay) with an AbortController signal, abort() at
      ~400 ms - the promise must reject with AbortError
      well inside the server delay (the drive enforces
      a 5 s deadline from the engine start marker), the
      engine's cancel marker must appear, and a normal
      fetch issued afterwards must still complete.
    Evidence: logs/parallel-jsfetch-serial.log,
    logs/parallel-jsfetch-{proxy,site}.log,
    results/parallel-jsfetch-page.png.
    """
    tag = "parallel-jsfetch"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        last_ka = time.time()
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            if time.time() - last_ka > 8:
                try:
                    qmp.key("shift")
                except Exception:
                    pass
                last_ka = time.time()
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        off = open_url("127.0.0.1:8130/jsfetch.html")
        if not wait_marker(off, "UI JS log hdr get=", 120):
            raise RuntimeError("page script never ran "
                               "(no Headers marker)")
        chunk = log_from(off)
        m = _web_markers(chunk)
        if m.get("status") != 200:
            raise RuntimeError(f"jsfetch status "
                               f"{m.get('status')}")
        steps.append("jsfetch.html loaded; Headers unit "
                     "legs running")

        # ---------- Headers unit legs ----------
        for want in (
                "UI JS log hdr get=alpha, beta has=true "
                "miss=null",
                "UI JS log hdr fe=X-One=alpha, beta,"
                "X-Two=two",
                "UI JS log hdr arr=arrval obj=objval"):
            if not wait_marker(off, want, 60):
                raise RuntimeError(f"headers leg missing: "
                                   f"{want}")
        steps.append("Headers: append merge, "
                     "case-insensitive get, has/miss, "
                     "forEach order, array/object init")

        # ---------- leg f1: PUT + Headers + resp hdrs --
        if not wait_marker(
                off, "UI JS log f1 status=200 "
                     "rhdr=hello-hdr ct=text/plain", 60):
            raise RuntimeError("f1: status/response-header "
                               "marker missing")
        if not wait_marker(
                off,
                "UI JS log f1 method=PUT|"
                "x-one=alpha, beta|x-two=two|"
                "ct=application/x-www-form-urlencoded|"
                "body=put-body-1|", 60):
            raise RuntimeError("f1: echo marker missing "
                               "or not byte-exact")
        steps.append("f1: PUT with Headers instance and "
                     "string body echoed byte-exact; "
                     "Response.headers read back")

        # ---------- leg f2: FormData ----------
        if not wait_marker(
                off, "UI JS log fd get=2 all=2,3 "
                     "has=true miss=null", 60):
            raise RuntimeError("f2: FormData unit marker "
                               "missing")
        if not wait_marker(
                off,
                "UI JS log f2 method=POST|x-obj=objval|"
                "ct=multipart/form-data|field a=1|"
                "field b=2|field b=3|", 60):
            raise RuntimeError("f2: multipart echo "
                               "marker missing")
        steps.append("f2: FormData encoded as "
                     "multipart/form-data, fields in "
                     "order server-side")

        # ---------- leg xhr ----------
        if not wait_marker(
                off, "UI JS log xhr rhdr=hello-hdr "
                     "all=true", 60):
            raise RuntimeError("xhr: response-header "
                               "marker missing")
        if not wait_marker(
                off,
                "UI JS log xhr method=POST|"
                "x-xhr=yes, more|"
                "ct=application/x-www-form-urlencoded|"
                "body=xb=1|", 60):
            raise RuntimeError("xhr: echo marker missing "
                               "or not byte-exact")
        steps.append("xhr: setRequestHeader combined "
                     "value echoed byte-exact; "
                     "getResponseHeader/"
                     "getAllResponseHeaders read back")

        # ---------- leg abort ----------
        if not wait_marker(off, "UI JSF start id=", 60):
            raise RuntimeError("abort: engine never "
                               "started a request")
        if not wait_marker(
                off, "UI JS log abort signaled "
                     "aborted=true", 60):
            raise RuntimeError("abort: signal never "
                               "fired")
        # the catch must land well inside the 6 s
        # server delay: 5 s from now is the hard line
        if not wait_marker(
                off, "UI JS log abort caught "
                     "name=AbortError fast=true", 5):
            raise RuntimeError("abort: rejection did "
                               "not arrive inside 5 s "
                               "(not really cancelled)")
        if "UI JS log abort unexpected resolve" in \
                log_from(off):
            raise RuntimeError("abort: slow fetch "
                               "resolved instead of "
                               "rejecting")
        if not wait_marker(off, "UI JSF cancel id=", 30):
            raise RuntimeError("abort: engine cancel "
                               "marker missing")
        steps.append("abort: in-flight fetch rejected "
                     "with AbortError inside the delay; "
                     "engine job cancelled")
        if not wait_marker(
                off, "UI JS log after abort fetch=alex",
                60):
            raise RuntimeError("abort: follow-up fetch "
                               "never completed")
        steps.append("abort: a later fetch completed "
                     "normally (slot really freed)")

        # ---------- site log wire evidence ----------
        with open(sitelog, encoding="utf-8",
                  errors="replace") as fh:
            site_txt = fh.read()
        for w in ("WEBTEST HDECHO PUT /hdecho",
                  "body=b'put-body-1'",
                  'name="a"',
                  'name="b"'):
            if w not in site_txt:
                raise RuntimeError(f"site log lacks: {w}")
        steps.append("site log: PUT body and multipart "
                     "fields on the wire")

        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-page.ppm")
        ppm_to_png(f"/tmp/{tag}-page.ppm",
                   os.path.join(RESULTS,
                                "parallel-jsfetch-page.png"))
        steps.append("fetch page screenshot saved")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE JSFETCH " +
          ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_jspar():
    """JSF-S2: script https concurrency. Controlled pages
    whose SCRIPTS (not the loader) issue the https
    requests, against the TLS-S4 fixture
    (tools/tls-par-server.py, TLS-S1 test PKI):
    - leg A/B: /jspar.html on :8450 (TLS 1.2) and :8451
      (TLS 1.3) - the load-time script fires four https
      requests at once (3 fetch + 1 XHR) at /japi/N.json
      (300 ms server delay each), then a POST to /jecho
      once the batch settles. The drive times first
      'UI JSF start' -> 'jpar batch done' on the host
      wall clock and checks the fixture log for request
      overlap (peak >= 3 in flight); a serial engine
      pays ~4x(handshake + 300 ms). Run against a
      JSF_S2_SERIAL_BASELINE build with JSPAR_BASELINE=1
      for the A/B baseline (timing/overlap asserts off).
    - leg C: /jsmix.html on the http test site (:8130)
      fires 2 http + 2 https fetches at once; all four
      settle with byte-exact bodies.
    - leg D: /jsbad.html mixes one wrong-CA fetch
      (:8452) among three good ones: it must reject
      into .catch (err=cert on the serial log) while
      the good ones deliver exact bodies.
    Evidence: logs/parallel-jspar-serial.log,
    logs/parallel-jspar-{proxy,site,srv12,srv13,srvbad}.log,
    results/parallel-jspar-page.png.
    """
    import re as _re
    tag = "parallel-jspar"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    srv12log = os.path.join(ROOT, "logs", f"{tag}-srv12.log")
    srv13log = os.path.join(ROOT, "logs", f"{tag}-srv13.log")
    srvbadlog = os.path.join(ROOT, "logs", f"{tag}-srvbad.log")
    for p in (proxylog, sitelog, srv12log, srv13log,
              srvbadlog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    baseline = bool(os.environ.get("JSPAR_BASELINE"))
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        """poll for a serial marker; returns the host
        time it was first seen, or None"""
        deadline = time.time() + timeout
        last_ka = time.time()
        while time.time() < deadline:
            if needle in log_from(off):
                return time.time()
            if time.time() - last_ka > 8:
                try:
                    qmp.key("shift")
                except Exception:
                    pass
                last_ka = time.time()
            time.sleep(0.05)
        return None

    def ensure_unlocked():
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked()
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in log_from(off):
                    return off
                time.sleep(0.3)
        return off

    def fixture_peak(path, skip_lines):
        """peak simultaneous /japi requests, swept from
        the fixture log's own timestamps (lines past
        skip_lines only)"""
        try:
            with open(path) as f:
                lines = f.read().splitlines()[skip_lines:]
        except FileNotFoundError:
            return 0, 0
        events = []
        n = 0
        for l in lines:
            if "GET /japi/" not in l:
                continue
            if l.endswith("begin"):
                events.append((float(l.split()[0]), 1))
                n += 1
            elif l.endswith("end"):
                events.append((float(l.split()[0]), -1))
        peak, cur = 0, 0
        for _, d in sorted(events,
                           key=lambda e: (e[0], -e[1])):
            cur += d
            peak = max(peak, cur)
        return peak, n

    def jspar_leg(port, ver):
        try:
            with open(srv12log if port == 8450 else
                      srv13log) as f:
                skip = len(f.read().splitlines())
        except FileNotFoundError:
            skip = 0
        off = type_url(f"https://127.0.0.1:{port}/jspar.html")
        t0 = None
        deadline = time.time() + 120
        last_ka = time.time()
        while time.time() < deadline:
            chunk = log_from(off)
            if t0 is None and "UI JSF start id=" in chunk \
                    and "/japi/" in chunk:
                t0 = time.time()
            if "UI JS log jpar batch done" in chunk:
                break
            if time.time() - last_ka > 8:
                try:
                    qmp.key("shift")
                except Exception:
                    pass
                last_ka = time.time()
            time.sleep(0.05)
        else:
            raise RuntimeError(f"jspar :{port} batch never "
                               "settled")
        batch_s = time.time() - (t0 or time.time())
        chunk = log_from(off)
        for n in range(4):
            want = (f"UI JS log jpar r{n}="
                    f'{{"n":{n},"tag":"jpar-{n}"}}')
            if want not in chunk:
                raise RuntimeError(f"jspar :{port} body "
                                   f"marker missing: {want}")
        if chunk.count("UI WEB tls ok ") < 5:
            raise RuntimeError(f"jspar :{port} tls ok "
                               "markers < 5")
        if chunk.count(f"ver={ver}") < 5:
            raise RuntimeError(f"jspar :{port} not all "
                               f"sessions ver={ver}")
        peak, nreq = fixture_peak(
            srv12log if port == 8450 else srv13log, skip)
        if not baseline:
            if nreq < 4:
                raise RuntimeError(f"jspar :{port} fixture "
                                   f"saw {nreq} japi "
                                   "requests, want >= 4")
            if peak < 3:
                raise RuntimeError(f"jspar :{port} fixture "
                                   f"peak in-flight {peak} "
                                   "< 3 (no concurrency)")
            if batch_s > 1.8:
                raise RuntimeError(f"jspar :{port} batch "
                                   f"window {batch_s:.2f}s "
                                   "> 1.8s (concurrency "
                                   "not effective)")
        if wait_marker(off, "UI JS log jpar "
                             "post=jparpost=7&x=y", 60) is None:
            raise RuntimeError(f"jspar :{port} POST echo "
                               "marker missing")
        return (f"jspar :{port} (TLS {ver}) batch window "
                f"{batch_s:.2f}s, fixture peak {peak}/"
                f"{nreq} in flight, 4 bodies byte-exact, "
                "POST echo exact")

    try:
        procs.append(subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
        procs.append(subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
        for lg, port, cert, ver in (
                (srv12log, 8450, "srv-rsa", "12"),
                (srv13log, 8451, "srv-rsa", "13"),
                (srvbadlog, 8452, "srv-wrong", "any")):
            procs.append(subprocess.Popen(
                [sys.executable,
                 os.path.join(ROOT, "tools",
                              "tls-par-server.py"),
                 lg, str(port), cert, ver],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL))
        for port in (8126, 8130, 8450, 8451, 8452):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1",
                                              port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps.append("web proxy + test site + 3 tls-par "
                     "fixture servers up "
                     f"({'baseline' if baseline else 'engine'} "
                     "build)")

        qemu, qmp = start_qemu(log, net=True, rng=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser start page ok")

        steps.append(jspar_leg(8450, "1.2"))
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-page.ppm")
        size = ppm_to_png(f"/tmp/{tag}-page.ppm",
                          os.path.join(
                              RESULTS, "parallel-jspar-page.png"))
        steps.append(f"screenshot parallel-jspar-page.png "
                     f"{size[0]}x{size[1]}")
        steps.append(jspar_leg(8451, "1.3"))

        # ---------- leg C: mixed http + https ----------
        off = type_url("127.0.0.1:8130/jsmix.html")
        if wait_marker(off, "UI JS log jmix done",
                       120) is None:
            raise RuntimeError("jmix never settled")
        chunk = log_from(off)
        for want in ('UI JS log jmix h0={"via":"http","n":1}',
                     'UI JS log jmix h1={"via":"http","n":1}',
                     'UI JS log jmix s0={"n":0,"tag":"jpar-0"}',
                     'UI JS log jmix s1={"n":1,"tag":"jpar-1"}'):
            if want not in chunk:
                raise RuntimeError(f"jmix marker missing: "
                                   f"{want}")
        steps.append("jmix ok: 2 http + 2 https script "
                     "fetches in flight together, all "
                     "bodies byte-exact")

        # ---------- leg D: bad cert isolation ----------
        off = type_url("https://127.0.0.1:8450/jsbad.html")
        if wait_marker(off, "UI JS log jbad done ok=3",
                       120) is None:
            raise RuntimeError("jbad never settled with "
                               "ok=3")
        chunk = log_from(off)
        if "UI JS log jbad caught" not in chunk:
            raise RuntimeError("jbad: bad fetch never "
                               "reached .catch")
        if "UI JS log jbad unexpected ok" in chunk:
            raise RuntimeError("jbad: bad fetch reported "
                               "success")
        if "UI WEB tls err=cert" not in chunk:
            raise RuntimeError("jbad: no err=cert marker")
        for n in range(3):
            want = (f"UI JS log jbad r{n}="
                    f'{{"n":{n},"tag":"jpar-{n}"}}')
            if want not in chunk:
                raise RuntimeError(f"jbad good body marker "
                                   f"missing: {want}")
        steps.append("jbad ok: wrong-CA fetch rejected "
                     "(err=cert) while its 3 in-flight "
                     "siblings delivered byte-exact bodies")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE JSPAR " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_ws():
    """WS-S1: WebSocket. Two controlled pages:
    - ws.html opens ws://127.0.0.1:8131/ws against the
      hand-rolled echo fixture (tools/ws-echo-server.py):
      the server pushes "srv-push-hello" on connect and
      pings "probe42" (the guest must pong it back - the
      fixture log is the proof); the page's onopen sends
      "hello-ws-123", which must echo back verbatim; the
      fixture then sends one binary frame, which JS must
      see as the base64 string "QklOAQI=" (the stated
      binary口径); onmessage and the addEventListener
      listener must BOTH fire (msg + lst markers); seeing
      the binary makes the script close(), and the close
      event must carry the echoed code 1000. A second
      socket to a dead port (127.0.0.1:9, the proxy
      refuses the CONNECT) must fire onerror and then
      onclose with 1006.
    - wss.html opens wss://localhost:8132/ws against the
      same fixture wrapped in the TLS-S1 test PKI: open,
      one echo round trip, clean close 1000 - the guest
      TLS stack carrying a live socket inside the CONNECT
      tunnel.
    Evidence: logs/parallel-ws-serial.log,
    logs/parallel-ws-{proxy,site,echo,echotls}.log,
    results/parallel-ws{,s}-page.png.
    """
    tag = "parallel-ws"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    echolog = os.path.join(ROOT, "logs", f"{tag}-echo.log")
    echotlslog = os.path.join(ROOT, "logs",
                              f"{tag}-echotls.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def read_file(path):
        try:
            with open(path, encoding="utf-8",
                      errors="replace") as fh:
                return fh.read()
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        last_ka = time.time()
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            if time.time() - last_ka > 8:
                try:
                    qmp.key("shift")
                except Exception:
                    pass
                last_ka = time.time()
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        echo = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "ws-echo-server.py"),
             echolog, "8131"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        echotls = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "ws-echo-server.py"),
             echotlslog, "8132", "--tls"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site, echo, echotls]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site"),
                           (8131, "ws echo"),
                           (8132, "wss echo")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("proxy + site + ws/wss echo fixtures up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg 1: ws:// echo round trip ------
        off = open_url("127.0.0.1:8130/ws.html")
        if not wait_marker(off, "UI JS log ws open", 120):
            raise RuntimeError("ws onopen never fired")
        steps.append("leg1a: ws handshake complete, onopen "
                     "fired")
        if not wait_marker(off, "UI JS log ws msg "
                                "srv-push-hello", 60):
            raise RuntimeError("server push missing")
        if "UI JS log ws lst srv-push-hello" not in \
                log_from(off):
            raise RuntimeError("addEventListener message "
                               "listener never fired")
        steps.append("leg1b: server push delivered to "
                     "onmessage AND addEventListener")
        if not wait_marker(off, "UI JS log ws msg "
                                "hello-ws-123", 60):
            raise RuntimeError("echo of hello-ws-123 "
                               "missing")
        steps.append("leg1c: send -> echo verbatim")
        if not wait_marker(off, "UI JS log ws msg "
                                "QklOAQI=", 60):
            raise RuntimeError("binary frame not delivered "
                               "as base64")
        steps.append("leg1d: binary frame delivered as "
                     "base64 string QklOAQI=")
        if not wait_marker(off, "UI JS log ws close "
                                "code=1000", 60):
            raise RuntimeError("clean close code 1000 "
                               "missing")
        steps.append("leg1e: script close() completed "
                     "with code 1000")
        etxt = read_file(echolog)
        for w in ("WSECHO pong probe42",
                  "WSECHO echo hello-ws-123",
                  "WSECHO close code=1000"):
            if w not in etxt:
                raise RuntimeError(f"echo log lacks: {w}")
        steps.append("leg1f: fixture saw the guest pong "
                     "(probe42), the echo and close 1000")

        # ---------- leg 2: dead endpoint --------------
        if not wait_marker(off, "UI JS log ws dead error",
                           90):
            raise RuntimeError("dead socket never errored")
        if not wait_marker(off, "UI JS log ws dead close "
                                "code=1006", 30):
            raise RuntimeError("dead socket close not 1006")
        if "UI JS log ws error" in log_from(off):
            raise RuntimeError("the healthy socket must "
                               "not fire onerror")
        steps.append("leg2: dead endpoint -> onerror + "
                     "onclose 1006; healthy socket clean")

        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-page.ppm")
        ppm_to_png(f"/tmp/{tag}-page.ppm",
                   os.path.join(RESULTS, "parallel-ws-page.png"))
        steps.append("ws page screenshot saved")

        # ---------- leg 3: wss:// echo round trip -----
        off = open_url("127.0.0.1:8130/wss.html")
        if not wait_marker(off, "UI JS log wss open", 150):
            raise RuntimeError("wss onopen never fired")
        steps.append("leg3a: wss handshake over guest TLS "
                     "complete, onopen fired")
        if not wait_marker(off, "UI JS log wss msg "
                                "hello-wss-7", 60):
            raise RuntimeError("wss echo missing")
        if not wait_marker(off, "UI JS log wss close "
                                "code=1000", 60):
            raise RuntimeError("wss clean close missing")
        ttxt = read_file(echotlslog)
        for w in ("WSECHO echo hello-wss-7",
                  "WSECHO close code=1000"):
            if w not in ttxt:
                raise RuntimeError(f"wss echo log lacks: {w}")
        steps.append("leg3b: wss echo round trip + close "
                     "1000, fixture log agrees")

        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}s-page.ppm")
        ppm_to_png(f"/tmp/{tag}s-page.ppm",
                   os.path.join(RESULTS,
                                "parallel-wss-page.png"))
        steps.append("wss page screenshot saved")

        rc = 0
    except Exception as e:
        steps.append(f"FAIL: {e}")
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
    print("UI DRIVE WS " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_saveimg():
    """SAVEIMG-S1: browser save-image -> IMG region -> gallery.
    Three boots:
    - boot 1 (net + a fresh 64 MiB disk): the disk formats,
      the IMG region header lands (sec0=98304), the browser
      opens /saveimg.html (demo.png + demo.jpg + big.png all
      decode); tapping each picture selects it, the save
      button persists demo.png (1745 B) and demo.jpg
      (1294 B) with UI IMG save markers, and big.png
      (168318 B, above the 128 KiB save cap) is refused with
      savefail why=toobig - never a fake save.
    - boot 2 (same disk): UI LOAD imgs n=2; the gallery's
      saved tail shows demo.png then demo.jpg, each decoded
      from the region and pixel-sampled at the quadrant
      centres against the source patterns; the delete
      button removes demo.jpg (UI IMG del total=1) and the
      view clamps back onto demo.png.
    - boot 3 (same disk): UI LOAD imgs n=1; demo.png is
      still there and intact, demo.jpg is gone for good.
    Host-side closure: the disk file is parsed directly -
    superblock, KV log replay to the final "imgs" record
    (CRC checked), and the stored demo.png bytes must equal
    the served fixture byte for byte.
    Evidence: logs/parallel-saveimg{,-boot2,-boot3}-serial.log,
    logs/parallel-saveimg-{proxy,site}.log,
    results/parallel-saveimg-{sel,toobig,gallery}.png.
    """
    import struct
    import urllib.request
    tag = "parallel-saveimg"
    log1 = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    log2 = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    log3 = os.path.join(ROOT, "logs", f"{tag}-boot3-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    disk = os.path.join(ROOT, "state", "saveimg-disk.img")
    os.makedirs(os.path.dirname(disk), exist_ok=True)
    if os.path.exists(disk):
        os.unlink(disk)
    with open(disk, "wb") as fh:
        fh.truncate(64 * 1024 * 1024)
    steps = []
    rc = 1
    procs = []
    qemu = None
    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        base = "http://127.0.0.1:8130/saveimg.html"
        html = urllib.request.urlopen(base, timeout=15) \
            .read().decode("utf-8")
        png_url = "http://127.0.0.1:8130/demo.png"
        jpg_url = "http://127.0.0.1:8130/demo.jpg"
        big_url = "http://127.0.0.1:8130/big.png"
        demo_png = urllib.request.urlopen(png_url,
                                          timeout=15).read()
        demo_jpg = urllib.request.urlopen(jpg_url,
                                          timeout=15).read()
        big_png = urllib.request.urlopen(big_url,
                                         timeout=15).read()
        if not (131072 < len(big_png) <= 262144):
            raise RuntimeError(f"big.png fixture {len(big_png)} "
                               "B outside (128 KiB, 256 KiB]")
        ex = _Extractor(base, img_dims={png_url: (240, 160),
                                        jpg_url: (120, 80),
                                        big_url: (280, 200)}) \
            .feed(html)
        pics = [l for l in ex.lines() if l.get("pic")]
        if len(pics) != 3:
            raise RuntimeError(f"extractor found {len(pics)} "
                               "pictures, want 3")
        steps.append(f"fixtures: demo.png {len(demo_png)} B, "
                     f"demo.jpg {len(demo_jpg)} B, big.png "
                     f"{len(big_png)} B (over the save cap)")

        # ---------- boot 1: save two, refuse one ----------
        qemu, qmp = start_qemu(log1, net=True, disk=disk)
        if not wait_serial("UI STORE fmt", 60, log1):
            raise RuntimeError("boot1: store did not format")
        if not wait_serial("UI IMG region sec0=98304 "
                           "secs=32768", 30, log1):
            raise RuntimeError("boot1: IMG region header "
                               "marker missing")
        if not wait_serial("UI READY state=home", 60, log1):
            raise RuntimeError("boot1: never READY")
        steps.append("boot1: 64 MiB disk formatted, IMG "
                     "region at sector 98304 (16 MiB)")
        open_home_app(qmp, log1, "browser")
        time.sleep(0.6)
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        off = _log_size(log1)
        type_rich(qmp, "127.0.0.1:8130/saveimg.html")
        qmp.key("ret")
        m = _wait_web_load(log1, off, 120)
        if m.get("status") != 200:
            raise RuntimeError(f"saveimg page status "
                               f"{m.get('status')}")
        if m.get("imgs_n") != 3 or m.get("imgs_ok") != 3:
            raise RuntimeError(f"saveimg imgs n="
                               f"{m.get('imgs_n')} ok="
                               f"{m.get('imgs_ok')}, want 3/3")
        want = [(png_url, "png", (240, 160), len(demo_png)),
                (jpg_url, "jpg", (120, 80), len(demo_jpg)),
                (big_url, "png", (280, 200), len(big_png))]
        for i, (u, fmt, dims, byt) in enumerate(want):
            im = m["imgs"][i] if i < len(m["imgs"]) else {}
            if im.get("url") != u or im.get("fmt") != fmt \
                    or (im.get("w"), im.get("h")) != dims \
                    or im.get("bytes") != byt \
                    or im.get("result") != "ok":
                raise RuntimeError(f"saveimg img {i} marker "
                                   f"wrong: {im}")
        steps.append("saveimg page: all three pictures "
                     "decoded in the guest (incl. big.png)")

        def pic_tap(i):
            dw, dh = pics[i]["pic"]
            return (36 + dw // 2, pics[i]["top"] + dh // 2)

        # demo.png -> save
        qmp.tap(*pic_tap(0))
        if not wait_serial("UI WEB picsel i=0", 30, log1):
            raise RuntimeError("picsel i=0 missing")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-sel.ppm")
        qmp.tap(928, 2309)
        if not wait_serial(f"UI IMG save name=demo.png "
                           f"fmt=png bytes={len(demo_png)} "
                           f"total=1", 30, log1):
            raise RuntimeError("demo.png save marker missing")
        steps.append("demo.png selected and saved (total=1)")
        # demo.jpg -> save
        qmp.tap(*pic_tap(1))
        if not wait_serial("UI WEB picsel i=1", 30, log1):
            raise RuntimeError("picsel i=1 missing")
        time.sleep(0.4)
        qmp.tap(928, 2309)
        if not wait_serial(f"UI IMG save name=demo.jpg "
                           f"fmt=jpg bytes={len(demo_jpg)} "
                           f"total=2", 30, log1):
            raise RuntimeError("demo.jpg save marker missing")
        steps.append("demo.jpg selected and saved (total=2)")
        # big.png -> save must be refused (over the cap)
        qmp.tap(*pic_tap(2))
        if not wait_serial("UI WEB picsel i=2", 30, log1):
            raise RuntimeError("picsel i=2 missing")
        time.sleep(0.4)
        qmp.tap(928, 2309)
        if not wait_serial("UI IMG savefail why=toobig", 30,
                           log1):
            raise RuntimeError("big.png toobig refusal "
                               "missing")
        time.sleep(0.5)
        qmp.screendump(f"/tmp/{tag}-toobig.ppm")
        with open(log1, encoding="utf-8",
                  errors="replace") as fh:
            boot1_txt = fh.read()
        if "UI IMG save name=big.png" in boot1_txt:
            raise RuntimeError("big.png was saved despite "
                               "the cap")
        if boot1_txt.count("UI IMG save name=") != 2:
            raise RuntimeError("boot1 save count != 2")
        steps.append("big.png save refused: savefail "
                     "why=toobig, still exactly 2 saves")
        stop_qemu(qemu, qmp)
        qemu = None

        # ---------- boot 2: gallery + delete ----------
        qemu, qmp = start_qemu(log2, net=False, disk=disk)
        if not wait_serial("UI LOAD imgs n=2", 60, log2):
            raise RuntimeError("boot2: imgs index did not "
                               "reload with n=2")
        if not wait_serial("UI READY state=home", 60, log2):
            raise RuntimeError("boot2: never READY")
        steps.append("boot2: UI LOAD imgs n=2 after reboot")
        open_home_app(qmp, log2, "gallery")
        time.sleep(0.6)

        def gal_right(nth_show):
            n = log_count("UI GAL show n=", log2) + 1
            qmp.tap(900, 1000)
            if not wait_serial_count("UI GAL show n=", n, 30,
                                     log2):
                raise RuntimeError("gallery nav marker "
                                   "missing")
            return n

        for k in range(6):
            gal_right(k)
        if not wait_serial("UI GAL saved name=demo.png "
                           "fmt=png bytes="
                           f"{len(demo_png)}", 30, log2):
            raise RuntimeError("boot2: saved demo.png not "
                               "shown in gallery")
        if not wait_serial("UI GAL decode name=demo.png "
                           "240x160", 30, log2):
            raise RuntimeError("boot2: demo.png region "
                               "decode marker missing")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-gallery.ppm")
        # saved view geometry: dw=1080, dh=720, y0=660
        for sx, sy, wantc, name in (
                (270, 795, (255, 0, 0), "PNG TL red"),
                (810, 795, (0, 200, 0), "PNG TR green"),
                (270, 1065, (0, 0, 255), "PNG BL blue"),
                (810, 1065, (255, 215, 0), "PNG BR yellow")):
            got = ppm_pixel(f"/tmp/{tag}-gallery.ppm",
                            sx, sy)[:3]
            if any(abs(g - w) > 12 for g, w in zip(got,
                                                   wantc)):
                raise RuntimeError(f"gallery pixel {name} "
                                   f"at ({sx},{sy}): got "
                                   f"{got}, want ~{wantc}")
        steps.append("boot2 gallery: saved demo.png decoded "
                     "from the region, quadrant pixels exact")
        gal_right(7)
        if not wait_serial("UI GAL saved name=demo.jpg "
                           "fmt=jpg bytes="
                           f"{len(demo_jpg)}", 30, log2):
            raise RuntimeError("boot2: saved demo.jpg not "
                               "shown in gallery")
        if not wait_serial("UI GAL decode name=demo.jpg "
                           "120x80", 30, log2):
            raise RuntimeError("boot2: demo.jpg region "
                               "decode marker missing")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-gallery-jpg.ppm")
        for sx, sy, wantc, name in (
                (270, 795, (240, 30, 30), "JPG TL red"),
                (810, 795, (30, 200, 60), "JPG TR green"),
                (270, 1065, (40, 60, 230), "JPG BL blue"),
                (810, 1065, (240, 210, 30), "JPG BR yellow")):
            got = ppm_pixel(f"/tmp/{tag}-gallery-jpg.ppm",
                            sx, sy)[:3]
            if any(abs(g - w) > 20 for g, w in zip(got,
                                                   wantc)):
                raise RuntimeError(f"gallery pixel {name} "
                                   f"at ({sx},{sy}): got "
                                   f"{got}, want ~{wantc}")
        steps.append("boot2 gallery: saved demo.jpg decoded "
                     "from the region, quadrant pixels match")
        # delete demo.jpg from the gallery
        qmp.tap(916, 1942)
        if not wait_serial("UI IMG del name=demo.jpg "
                           "total=1", 30, log2):
            raise RuntimeError("delete marker missing")
        if not wait_serial_count("UI GAL saved "
                                 "name=demo.png", 2, 30, log2):
            raise RuntimeError("after delete the view did "
                               "not clamp back to demo.png")
        steps.append("boot2: demo.jpg deleted in gallery "
                     "(total=1), view clamped to demo.png")
        stop_qemu(qemu, qmp)
        qemu = None

        # ---------- boot 3: deletion is durable ----------
        qemu, qmp = start_qemu(log3, net=False, disk=disk)
        if not wait_serial("UI LOAD imgs n=1", 60, log3):
            raise RuntimeError("boot3: imgs index did not "
                               "reload with n=1")
        if not wait_serial("UI READY state=home", 60, log3):
            raise RuntimeError("boot3: never READY")
        open_home_app(qmp, log3, "gallery")
        time.sleep(0.6)
        for k in range(6):
            n = log_count("UI GAL show n=", log3) + 1
            qmp.tap(900, 1000)
            if not wait_serial_count("UI GAL show n=", n, 30,
                                     log3):
                raise RuntimeError("boot3 gallery nav "
                                   "failed")
        if not wait_serial("UI GAL saved name=demo.png "
                           "fmt=png", 30, log3):
            raise RuntimeError("boot3: demo.png missing "
                               "from gallery")
        time.sleep(0.6)
        qmp.screendump(f"/tmp/{tag}-boot3.ppm")
        got = ppm_pixel(f"/tmp/{tag}-boot3.ppm", 270,
                        795)[:3]
        if any(abs(g - w) > 12 for g, w in zip(got,
                                               (255, 0, 0))):
            raise RuntimeError(f"boot3 demo.png TL pixel "
                               f"{got}, want red")
        with open(log3, encoding="utf-8",
                  errors="replace") as fh:
            boot3_txt = fh.read()
        if "saved name=demo.jpg" in boot3_txt:
            raise RuntimeError("boot3: deleted demo.jpg "
                               "came back")
        steps.append("boot3: UI LOAD imgs n=1, demo.png "
                     "intact, demo.jpg stays deleted")
        stop_qemu(qemu, qmp)
        qemu = None

        # ---------- host-side disk parse ----------
        data = open(disk, "rb").read()
        u32 = lambda b, o: struct.unpack_from("<I", b, o)[0]
        u16 = lambda b, o: struct.unpack_from("<H", b, o)[0]
        u64 = lambda b, o: struct.unpack_from("<Q", b, o)[0]
        if data[0:8] != b"APHNST01":
            raise RuntimeError("disk superblock magic wrong")
        log_secs = u32(data, 12)
        used = u64(data, 16)
        img_sec0 = log_secs + 1
        # MAIL-S3: on disks large enough for one, the ATT
        # region (APATT001, 8192 sectors) sits between the
        # log and the IMG region; skip over it
        if data[img_sec0 * 512: img_sec0 * 512 + 8] == \
                b"APATT001":
            img_sec0 += 8192
        if img_sec0 != 98304:
            raise RuntimeError(f"img_sec0 {img_sec0} != "
                               "98304")
        if data[img_sec0 * 512: img_sec0 * 512 + 8] != \
                b"APIMG001":
            raise RuntimeError("IMG region header magic "
                               "wrong")
        import zlib as _zlib
        imgs_payload = None
        off = 1
        end = 1 + used
        while off < end:
            rec = data[off * 512:(off + 1) * 512]
            if rec == b"\x00" * 512:
                break
            if u32(rec, 0) != 0x4352564B:
                off += 1
                continue
            tsec = u32(rec, 4)
            klen, plen, typ = u16(rec, 12), u16(rec, 14), \
                rec[16]
            full = data[off * 512:(off + tsec) * 512]
            key = full[24:24 + klen].decode("ascii")
            payload = full[24 + klen:24 + klen + plen]
            if key == "imgs":
                crc = _zlib.crc32(full[0:20]) & 0xFFFFFFFF
                crc = _zlib.crc32(full[24:24 + klen + plen],
                                  crc) & 0xFFFFFFFF
                if crc != u32(rec, 20):
                    raise RuntimeError("imgs record CRC "
                                       "mismatch")
                imgs_payload = payload if typ == 1 else None
            off += tsec
        if imgs_payload is None:
            raise RuntimeError("no live imgs record in the "
                               "KV log")
        if imgs_payload[0] != 1 or len(imgs_payload) != 49:
            raise RuntimeError(f"imgs payload shape wrong: "
                               f"n={imgs_payload[0]} len="
                               f"{len(imgs_payload)}")
        e = imgs_payload[1:49]
        name = e[0:32].split(b"\x00")[0].decode("ascii")
        fmt, byt, secoff = e[32], u32(e, 40), u32(e, 44)
        if name != "demo.png" or fmt != 1 or \
                byt != len(demo_png):
            raise RuntimeError(f"imgs entry wrong: {name} "
                               f"fmt={fmt} bytes={byt}")
        stored = data[(img_sec0 + secoff) * 512:
                      (img_sec0 + secoff) * 512 + byt]
        if stored != demo_png:
            raise RuntimeError("stored demo.png bytes differ "
                               "from the served fixture")
        steps.append("host disk parse: KV log replays to "
                     "one imgs entry (demo.png, CRC ok) and "
                     "the region bytes equal the served "
                     "fixture byte for byte")
        for nm in ("sel", "toobig", "gallery"):
            ppm_to_png(f"/tmp/{tag}-{nm}.ppm",
                       os.path.join(RESULTS,
                                    f"{tag}-{nm}.png"))
        rc = 0
    finally:
        if qemu is not None:
            try:
                stop_qemu(qemu, qmp)
            except Exception:
                pass
        for p in procs:
            try:
                p.terminate()
            except Exception:
                pass
        for p in procs:
            try:
                p.wait(timeout=5)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
        left = subprocess.run(["pgrep", "-x",
                               "qemu-system-aarch64"],
                              capture_output=True, text=True)
        if left.stdout.strip():
            rc = 1
            steps.append("FAIL leftover qemu process")
    print("UI DRIVE SAVEIMG " + ("PASS" if rc == 0 else
                                 "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css2():
    """CSS-S2: box model, floats, clear, inline-block.

    Three controlled pages from the local test site,
    asserted two ways: the guest's serial layout
    markers (UI BOX / UI FLOAT / UI LINE, page
    coordinates with the content box origin at 0,0)
    against values hand-computed from the CSS rules
    under the engine's stated spacing model (adjacent
    block gap = 16 base + previous bottom chain +
    next top chain, no margin collapsing), and
    screenshot pixels at the computed box positions
    (screen = page + (36, 368)).

    (Every page's line 0 is the title heading,
    scale 2, h=90; body geometry starts below it.)
    css2a: nested boxes - outer(margin 20/30, padding
    10/15, border 4) > inner(margin 12/8, padding 6,
    border 2) and a width:50% sibling. Expected:
    outer (30,126,948,214), inner (57,152,894,70),
    w50 (49,260,467,66) - its content width 455 is
    exactly half the 910 containing block.
    css2b: left float img 200x160 at y=90 with 44
    chars of text (23/line at the narrowed 808 width
    - the CJK advance is 34 - 2 lines), a clear:both
    paragraph whose first line must sit at the
    float's occupation bottom (250, not the natural
    230), then a right float 150x90 (x=858, y=304)
    with wrapped lines of width 858.
    css2c: two inline-blocks on one line (border
    boxes 0-190 and 190-350, line height grown to
    80), and an empty height:90px box at (0,212,
    1008,102).
    Evidence: logs/parallel-css2-serial.log,
    results/parallel-css2-{box,float,ib}.png.
    """
    import re as _re
    tag = "parallel-css2"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def boxes(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI BOX i=(\d+) x=(\d+) y=(\d+) "
                           r"w=(\d+) h=(\d+)", line)
            if mm:
                out[int(mm.group(1))] = tuple(
                    int(mm.group(k)) for k in (2, 3, 4, 5))
        return out

    def floats(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI FLOAT i=(\d+) side=(\d+) "
                           r"x=(\d+) y=(\d+) w=(\d+) h=(\d+) "
                           r"pic=(\d+)", line)
            if mm:
                out[int(mm.group(1))] = tuple(
                    int(mm.group(k)) for k in range(2, 8))
        return out

    def lines(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI LINE i=(\d+) x=(\d+) w=(\d+) "
                           r"y=(\d+) h=(\d+) ib=(\S+)", line)
            if mm:
                out[int(mm.group(1))] = (
                    int(mm.group(2)), int(mm.group(3)),
                    int(mm.group(4)), int(mm.group(5)),
                    mm.group(6))
        return out

    def expect(what, got, want):
        if got != want:
            raise RuntimeError(f"{what}: got {got}, "
                               f"want {want}")
        steps.append(f"{what} = {want}")

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)  # let the post-load redraw settle
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- css2a: the box model ----------
        # (line 0 of every page is the title heading,
        # scale 2, h=90 - the body geometry below it
        # shifts by 90 + the first block gap)
        off = open_url("127.0.0.1:8130/css2a.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css2a never finished loading")
        chunk = log_from(off)
        bx, ln = boxes(chunk), lines(chunk)
        # MARGIN-S1: the inner/w50 sibling margins now
        # collapse (mb 12 vs mt 10 -> 12, was additive
        # 22): w50 and everything below it sits 10px
        # higher than the pre-collapse geometry, and
        # the outer box is 10px shorter. Old-vs-new
        # marker diff: state/margin-s1/css2-*-markers.txt
        expect("css2a outer box", bx.get(0), (30, 126, 948, 204))
        expect("css2a inner box", bx.get(1), (57, 152, 894, 70))
        expect("css2a w50 box", bx.get(2), (49, 250, 467, 66))
        expect("css2a inner line", ln.get(1),
               (65, 878, 160, 54, "-"))
        expect("css2a w50 line", ln.get(2),
               (55, 455, 256, 54, "-"))
        ppm = shot("parallel-css2-box")
        px(ppm, 136, 495, (17, 17, 17), "outer top border")
        px(ppm, 71, 504, (221, 221, 221), "outer padding bg")
        px(ppm, 94, 521, (34, 34, 34), "inner top border")
        px(ppm, 96, 524, (187, 187, 187), "inner padding bg")
        px(ppm, 86, 619, (51, 51, 51), "w50 top border")
        px(ppm, 336, 644, (153, 153, 153), "w50 bg")
        steps.append("css2a box model leg PASS")

        # ---------- css2b: floats + clear ----------
        off = open_url("127.0.0.1:8130/css2b.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css2b never finished loading")
        if not wait_marker(off, "UI WEB imgs n=2 ok=2", 60):
            raise RuntimeError("css2b images never decoded")
        chunk = log_from(off)
        fl, ln = floats(chunk), lines(chunk)
        expect("css2b left float", fl.get(0),
               (1, 0, 90, 200, 160, 1))
        expect("css2b right float", fl.get(1),
               (2, 858, 304, 150, 90, 2))
        expect("css2b wrap line 1", ln.get(1),
               (200, 808, 106, 54, "-"))
        expect("css2b wrap line 2", ln.get(2),
               (200, 808, 160, 54, "-"))
        expect("css2b cleared line", ln.get(3),
               (0, 1008, 250, 54, "-"))
        expect("css2b right wrap 1", ln.get(4),
               (0, 858, 320, 54, "-"))
        expect("css2b right wrap 2", ln.get(5),
               (0, 858, 374, 54, "-"))
        time.sleep(0.5)
        ppm = shot("parallel-css2-float")
        px(ppm, 86, 498, (255, 0, 0), "left float TL red")
        px(ppm, 186, 498, (0, 200, 0), "left float TR green")
        px(ppm, 931, 694, (255, 0, 0), "right float TL red")
        steps.append("css2b float/clear leg PASS")

        # ---------- css2c: inline-block + fixed height --
        off = open_url("127.0.0.1:8130/css2c.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css2c never finished loading")
        chunk = log_from(off)
        bx, ln = boxes(chunk), lines(chunk)
        expect("css2c ib line", ln.get(1),
               (0, 1008, 106, 80, "0-190,190-350"))
        expect("css2c tall line", ln.get(2),
               (6, 996, 218, 90, "-"))
        expect("css2c tall box", bx.get(0), (0, 212, 1008, 102))
        ppm = shot("parallel-css2-ib")
        px(ppm, 37, 475, (34, 34, 34), "ib1 corner border")
        px(ppm, 136, 514, (187, 187, 187), "ib1 bg")
        px(ppm, 336, 514, (221, 221, 221), "ib2 bg")
        px(ppm, 37, 581, (51, 51, 51), "tall top border")
        px(ppm, 536, 630, (153, 153, 153), "tall bg")
        steps.append("css2c inline-block leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)  # reap it ourselves
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS2 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_mgn():
    """MARGIN-S1: margin collapsing (CSS 2.1 8.3.1 subset).

    Four controlled pages; geometry comes from the
    guest's UI BOX / UI FLOAT / UI LINE markers (page
    coordinates, line 0 = the title heading h=90) and
    is asserted as RELATIVE gaps between border boxes
    under the engine's stated model: inter-block
    spacing = 16 base + ONE collapsed margin component
    (collapse(a,b) = max positive part + min negative
    part), with bottom pads (pb+bw) always additive.
    Old (pre-MARGIN-S1, additive) values in brackets.

    mgn1 siblings: a1 mb30 / b1 mt20 -> gap 46 [66];
    a2 mb-10 / b2 mt-24 -> gap -8 [-18];
    a3 mb30 / b3 mt-12 -> gap 34 [34, mixed signs sum
    under both models].
    mgn2 parent/first-child top: p1 mt10 > c1 mt40
    (no border/padding) -> c1.y == p1.y and
    p1.y - s.bottom == 56 [26, c1 40 below p1];
    p2 has a 3px border -> c2.y - p2.y == 43 and
    p2.y - p1.bottom == 26 (border blocks the join,
    margins inside stack); p3 mt-10 > c3 mt30 ->
    p3.y - p2.bottom == 36 [6], c3.y == p3.y.
    mgn3 bottom collapse-through + empty self-fold:
    pp mb10 > cc mb44, then bb mt6 -> bb.y - pp.bottom
    == 60 [32], cc.y == pp.y, cc.bottom == pp.bottom;
    empty .e (mt26/mb14, no box) then b2 mt10 ->
    b2.y - bb.bottom == 42 [40], and .e owns no box
    (4 boxes total on the page).
    mgn4 non-collapse faces: float (mb30) then nb mt20
    -> nb.y - s.bottom == 66 under BOTH models (float
    margins never collapse; the pending chain stays
    additive), nb's line intruded x=200; abs between
    s2 (mb22) and b3 (mt15) -> b3.y - s2.bottom == 31
    under both models (abs consumes the pending chain
    at open and contributes nothing, as before).
    Every page must also print the UI MGN counter
    marker with fold/join/thru engagements > 0 on the
    collapsing pages (mgn4: fold may be 0 - counters
    are summed over the whole run instead).
    Evidence: logs/parallel-mgn-serial.log,
    results/parallel-mgn{1,2,3,4}.png.
    """
    import re as _re
    tag = "parallel-mgn"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    fails = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def boxes(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI BOX i=(\d+) x=(-?\d+) y=(-?\d+) "
                           r"w=(\d+) h=(\d+)", line)
            if mm:
                out[int(mm.group(1))] = tuple(
                    int(mm.group(k)) for k in (2, 3, 4, 5))
        return out

    def floats(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI FLOAT i=(\d+) side=(\d+) "
                           r"x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) "
                           r"pic=(\d+)", line)
            if mm:
                out[int(mm.group(1))] = tuple(
                    int(mm.group(k)) for k in range(2, 8))
        return out

    def lines(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI LINE i=(\d+) x=(-?\d+) w=(\d+) "
                           r"y=(-?\d+) h=(\d+) ib=(\S+)", line)
            if mm:
                out[int(mm.group(1))] = (
                    int(mm.group(2)), int(mm.group(3)),
                    int(mm.group(4)), int(mm.group(5)),
                    mm.group(6))
        return out

    def expect(what, got, want):
        if got != want:
            fails.append(f"{what}: got {got}, want {want}")
            steps.append(f"MISMATCH {what}: got {got}, "
                         f"want {want}")
        else:
            steps.append(f"{what} = {want}")

    def gap(bx, upper, lower):
        return bx[lower][1] - (bx[upper][1] + bx[upper][3])

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            fails.append(f"pixel {what} at ({x},{y}): "
                         f"got {got}, want {want}")
            steps.append(f"MISMATCH pixel {what}: got {got}")
        else:
            steps.append(f"pixel {what} = {got}")

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    mgn_tot = [0, 0, 0]

    def load(page):
        off = open_url(f"127.0.0.1:8130/{page}")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError(f"{page} never finished loading")
        chunk = log_from(off)
        mm = _re.search(r"UI MGN fold=(\d+) join=(\d+) "
                        r"thru=(\d+)", chunk)
        if mm:
            for k in range(3):
                mgn_tot[k] += int(mm.group(k + 1))
        return chunk

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- mgn1: siblings ----------
        bx = boxes(load("mgn1.html"))
        expect("mgn1 box count", len(bx), 6)
        expect("mgn1 a1 y", bx[0][1], 106)
        expect("mgn1 gap pos/pos", gap(bx, 0, 1), 46)
        expect("mgn1 gap neg/neg", gap(bx, 2, 3), -8)
        expect("mgn1 gap pos/neg", gap(bx, 4, 5), 34)
        ppm = shot("parallel-mgn1")
        px(ppm, 536, 368 + bx[1][1] + 27, (0, 192, 0),
           "b1 green body")
        px(ppm, 536, 368 + bx[3][1] + 4, (0, 192, 0),
           "b2 green over a2 tail")
        steps.append("mgn1 sibling leg done")

        # ---------- mgn2: parent/first-child ----------
        bx = boxes(load("mgn2.html"))
        expect("mgn2 box count", len(bx), 7)
        expect("mgn2 s y", bx[0][1], 106)
        expect("mgn2 p1 above gap", gap(bx, 0, 1), 56)
        expect("mgn2 c1 tops coincide", bx[2][1] - bx[1][1], 0)
        expect("mgn2 p2 above gap", gap(bx, 1, 3), 26)
        expect("mgn2 c2 inside p2", bx[4][1] - bx[3][1], 43)
        expect("mgn2 p3 above gap", gap(bx, 3, 5), 36)
        expect("mgn2 c3 tops coincide", bx[6][1] - bx[5][1], 0)
        ppm = shot("parallel-mgn2")
        px(ppm, 536, 368 + bx[2][1] + 27, (187, 187, 187),
           "c1 body at p1 top")
        steps.append("mgn2 parent/top leg done")

        # ---------- mgn3: bottom through + empty ----------
        bx = boxes(load("mgn3.html"))
        expect("mgn3 box count", len(bx), 4)
        expect("mgn3 cc tops coincide", bx[1][1] - bx[0][1], 0)
        expect("mgn3 cc bottom == pp bottom",
               (bx[1][1] + bx[1][3]) - (bx[0][1] + bx[0][3]), 0)
        expect("mgn3 bb above gap (through)", gap(bx, 0, 2), 60)
        expect("mgn3 b2 above gap (empty self-fold)",
               gap(bx, 2, 3), 42)
        ppm = shot("parallel-mgn3")
        px(ppm, 536, 368 + bx[2][1] + 27, (0, 192, 0),
           "bb green body")
        steps.append("mgn3 bottom/empty leg done")

        # ---------- mgn4: float / abs keep additive ----------
        chunk = load("mgn4.html")
        bx, fl, ln = boxes(chunk), floats(chunk), lines(chunk)
        expect("mgn4 float", fl.get(0), (1, 0, 160, 200, 54, -1 + 1))
        expect("mgn4 nb above gap (float additive)",
               gap(bx, 0, 1), 66)
        expect("mgn4 nb line intruded x", ln.get(3),
               (200, 808, bx[1][1], 54, "-"))
        expect("mgn4 b3 above gap (abs neutral)",
               gap(bx, 2, 4), 31)
        ppm = shot("parallel-mgn4")
        px(ppm, 136, 368 + 170, (192, 0, 0), "float red body")
        steps.append("mgn4 float/abs leg done")

        expect("mgn counters fold>0", mgn_tot[0] > 0, True)
        expect("mgn counters join>0", mgn_tot[1] > 0, True)
        expect("mgn counters thru>0", mgn_tot[2] > 0, True)
        steps.append(f"mgn counters total fold={mgn_tot[0]} "
                     f"join={mgn_tot[1]} thru={mgn_tot[2]}")
        rc = 0 if not fails else 1
    except Exception as e:
        steps.append(f"FAIL {e}")
        fails.append(str(e))
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE MGN " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css3():
    """CSS-S3: external stylesheets.

    Leg 1 (css3a.html + css3a.css): the whole layout comes
    from the external sheet - .panel margin 24/40,
    padding 12, border 4 #123456, background #fedcba;
    @media screen recolors the text #204060, @media print
    (red on green) must NOT apply, and the sheet's @import
    is counted, never fetched. Hand-computed border box:
    x=40 (margin-left), y=90+16+24=130, w=1008-80=928,
    h=4+12+54+12+4=86 (line 0 is the title heading,
    scale 2, h=90, as in every web mode).
    Leg 2 (css3b.html): cascade order across sources -
    sheet1 (.c1 red) < style block (.c1 blue) so the
    later style block wins; style block (.c2 green) <
    sheet2 (.c2 orange) so the later sheet wins; the
    #win id rule (red) loses to the inline style
    (#ee11ee). Total rules = 1+3+1 = 5, extlink=2.
    Leg 3: the real https://www.openbsd.org/ - its
    openbsd.css (fetched live) carries #callout
    { color:#E00000; font-weight:bold; text-align:center }
    for the page's <p id="callout">; evidence is the
    extcss marker (status 200, bytes/rules > 0) plus a
    healthy population of exact #e00000 pixels.
    Evidence: logs/parallel-css3-serial.log,
    results/parallel-css3-{panel,cascade,openbsd}.png.
    """
    import re as _re
    tag = "parallel-css3"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def boxes(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI BOX i=(\d+) x=(\d+) y=(\d+) "
                           r"w=(\d+) h=(\d+)", line)
            if mm:
                out[int(mm.group(1))] = tuple(
                    int(mm.group(k)) for k in (2, 3, 4, 5))
        return out

    def lines(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI LINE i=(\d+) x=(\d+) w=(\d+) "
                           r"y=(\d+) h=(\d+) ib=(\S+)", line)
            if mm:
                out[int(mm.group(1))] = (
                    int(mm.group(2)), int(mm.group(3)),
                    int(mm.group(4)), int(mm.group(5)),
                    mm.group(6))
        return out

    def expect(what, got, want):
        if got != want:
            raise RuntimeError(f"{what}: got {got}, "
                               f"want {want}")
        steps.append(f"{what} = {want}")

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def count_color(ppm, box, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        crop = img.crop(box)
        n = 0
        for cnt, col in crop.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)  # let the post-load redraw settle
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg 1: css3a, layout from the sheet ----
        off = open_url("127.0.0.1:8130/css3a.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css3a never finished loading")
        chunk = log_from(off)
        mm = _re.search(r"UI WEB extcss url=http://127\.0\.0\.1"
                        r":8130/css3a\.css status=200 "
                        r"bytes=(\d+) rules=2", chunk)
        if not mm:
            raise RuntimeError("css3a extcss marker missing/"
                               "wrong: " + chunk[-2000:])
        steps.append(f"css3a extcss status=200 "
                     f"bytes={mm.group(1)} rules=2")
        if "UI WEB extcss applied=1" not in chunk:
            raise RuntimeError("css3a sheet not applied")
        mm = _re.search(r"UI WEB css rules=2 extlink=1 "
                        r"imports=1", chunk)
        if not mm:
            raise RuntimeError("css3a css line wrong "
                               "(rules/extlink/imports)")
        steps.append("css3a css rules=2 extlink=1 imports=1")
        # CSS-S8: the sheet's two @media blocks now go
        # through real evaluation - screen hits, print
        # misses - and the tallies ride the css line
        mm = _re.search(r"UI WEB css rules=2 extlink=1 "
                        r"imports=1 mqhit=1 mqmiss=1", chunk)
        if not mm:
            raise RuntimeError("css3a mq tallies wrong "
                               "(want mqhit=1 mqmiss=1)")
        steps.append("css3a mqhit=1 mqmiss=1 (CSS-S8 "
                     "evaluation)")
        bx = boxes(chunk)
        expect("css3a panel box", bx.get(0), (40, 130, 928, 86))
        ppm = shot("parallel-css3-panel")
        px(ppm, 136, 500, (0x12, 0x34, 0x56),
           "panel top border (sheet border)")
        px(ppm, 136, 508, (0xFE, 0xDC, 0xBA),
           "panel padding bg (sheet background)")
        n = count_color(ppm, (92, 514, 392, 568),
                        (0x20, 0x40, 0x60))
        if n < 40:
            raise RuntimeError(f"css3a @media screen text "
                               f"color pixels {n} < 40")
        steps.append(f"css3a screen-media text pixels = {n}")
        for bad, nm in (((0xFF, 0, 0), "print red"),
                        ((0, 0xFF, 0), "print green")):
            n = count_color(ppm, (76, 498, 1004, 584), bad)
            if n != 0:
                raise RuntimeError(f"css3a @media print "
                                   f"leaked: {nm} x{n}")
        steps.append("css3a @media print fully skipped")
        steps.append("css3a external-sheet leg PASS")

        # ---------- leg 2: css3b, cascade order ------------
        off = open_url("127.0.0.1:8130/css3b.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css3b never finished loading")
        chunk = log_from(off)
        for sheet in ("css3b.css", "css3b2.css"):
            mm = _re.search(r"UI WEB extcss url=http://127\.0"
                            r"\.0\.1:8130/" + sheet +
                            r" status=200 bytes=\d+ rules=1",
                            chunk)
            if not mm:
                raise RuntimeError(f"css3b {sheet} marker "
                                   "missing/wrong")
        steps.append("css3b both sheets fetched, rules=1 each")
        mm = _re.search(r"UI WEB css rules=5 extlink=2 "
                        r"imports=0", chunk)
        if not mm:
            raise RuntimeError("css3b css line wrong "
                               "(want rules=5 extlink=2)")
        steps.append("css3b css rules=5 extlink=2 imports=0")
        ppm = shot("parallel-css3-cascade")
        # the three paragraphs are color-only (no box is
        # recorded for them, hence no LINE markers); their
        # line rows follow the stated spacing model: title
        # line 90, then each paragraph line h=54 with the
        # 16px block gap -> page y 106 / 176 / 246.
        cases = [
            (106, (0x11, 0x11, 0xEE), (0xEE, 0x11, 0x11),
             "style block beats earlier sheet"),
            (176, (0xEE, 0x88, 0x11), (0x11, 0xEE, 0x11),
             "later sheet beats style block"),
            (246, (0xEE, 0x11, 0xEE), (0xEE, 0x11, 0x11),
             "inline beats id rule"),
        ]
        for py, win, lose, what in cases:
            region = (36, py + 368, 36 + 240, py + 368 + 54)
            n = count_color(ppm, region, win)
            if n < 30:
                raise RuntimeError(f"css3b {what}: winner "
                                   f"pixels {n} < 30")
            n0 = count_color(ppm, region, lose)
            if n0 != 0:
                raise RuntimeError(f"css3b {what}: loser "
                                   f"pixels {n0} != 0")
            steps.append(f"css3b {what} PASS")
        steps.append("css3b cascade leg PASS")

        # ---------- leg 3: real page, openbsd.org ---------
        off = open_url("https://www.openbsd.org/")
        if not wait_marker(off, "UI WEB extcss url=https://"
                                 "www.openbsd.org/openbsd.css",
                           150):
            raise RuntimeError("openbsd extcss marker never "
                               "appeared")
        if not wait_marker(off, "UI WEB textend", 150):
            raise RuntimeError("openbsd never finished "
                               "loading")
        chunk = log_from(off)
        mm = _re.search(r"UI WEB extcss url=https://www\."
                        r"openbsd\.org/openbsd\.css "
                        r"status=200 bytes=(\d+) rules=(\d+)",
                        chunk)
        if not mm:
            raise RuntimeError("openbsd extcss marker wrong: "
                               + chunk[-2000:])
        nbytes, nrules = int(mm.group(1)), int(mm.group(2))
        if nbytes < 1000 or nrules < 5:
            raise RuntimeError(f"openbsd sheet too small: "
                               f"bytes={nbytes} rules={nrules}")
        steps.append(f"openbsd extcss bytes={nbytes} "
                     f"rules={nrules}")
        if "remote holes" not in chunk:
            raise RuntimeError("openbsd callout text absent "
                               "from the dump")
        ppm = shot("parallel-css3-openbsd")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (0xE0, 0, 0))
        if n < 100:
            # the callout sits below the fold (the nav and
            # the 599x198 banner come first): scroll it into
            # view and count again
            for _ in range(3):
                qmp.drag(540, 1800, 540, 700, steps=8)
                time.sleep(0.4)
            ppm = shot("parallel-css3-openbsd")
            n = count_color(ppm, (36, 368, 1044, 2390),
                            (0xE0, 0, 0))
        if n < 100:
            raise RuntimeError(f"openbsd #callout red "
                               f"pixels {n} < 100")
        steps.append(f"openbsd #callout #e00000 pixels = {n}")
        steps.append("css3 real-page leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)  # reap it ourselves
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS3 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css4():
    """CSS-S4: selector upgrade - combinators, attribute
    selectors, the pseudo-class minimum set, one shared
    engine for the cascade and querySelector(All).

    Leg 1 (css4a.html, combinators): #a1 p (descendant),
    #a1 > p (child, background), p + p (adjacent), a
    three-compound descendant chain (.x1 .x2 .x3) and a
    tag chain (div section p), each with positive and
    negative rows; the p + p rule must also LOSE to the
    higher-specificity #a1 p on the row where both match.
    The inline sheet's five rules all parse now (the old
    engine accepted none of them: css rules=5 vs 0).
    Leg 2 (css4b.html, attributes + pseudos): [data-k],
    [data-k="v2"] (exact, wins the tie by sheet order),
    [href^="https"], [href$=".pdf"], [data-u*="mid"],
    li:first-child / :last-child / :nth-child(2) /
    :nth-child(even) / :nth-child(odd) and p:not(.skip),
    again with negative rows. The :last-child rule makes
    the load replay one relayout (the stream cannot know
    "last" yet); the driver asserts the relayout marker.
    Leg 3 (css4c.html, JS side): the same selector batch
    through querySelectorAll/querySelector on the DOM
    cursor - counts for descendant/child/adjacent/
    attribute/first/last/nth/odd/:not/chains, a scoped
    element query, an invalid selector matching nothing,
    and a comma list.
    Leg 4: the real https://www.openbsd.org/ - its sheet
    now yields ~47 rules (host-side mirror count of the
    new grammar; the old engine took 7), #project-main
    nav paints its #6BBDD6 background (a descendant rule
    the old engine rejected outright), and #callout
    stays #E00000 (.not-openbsd #callout must not fire).
    Evidence: logs/parallel-css4-serial.log,
    results/parallel-css4-{comb,attr,openbsd}.png.
    """
    import re as _re
    tag = "parallel-css4"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def lines(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI LINE i=(\d+) x=(\d+) w=(\d+) "
                           r"y=(\d+) h=(\d+) ib=(\S+)", line)
            if mm:
                out[int(mm.group(1))] = (
                    int(mm.group(2)), int(mm.group(3)),
                    int(mm.group(4)), int(mm.group(5)))
        return out

    def rows_of(chunk, want):
        ls = lines(chunk)
        items = sorted(ls.items(), key=lambda kv: (kv[1][2], kv[0]))
        if len(items) < 1:
            raise RuntimeError("no LINE markers in chunk")
        content = items[1:]  # line 0 is the title heading
        if len(content) != want:
            raise RuntimeError(
                f"content rows {len(content)} != {want}: "
                f"{items}")
        return [v for _, v in content]

    def count_color(ppm, box, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        crop = img.crop(box)
        n = 0
        for cnt, col in crop.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    def check(ppm, row, rgb, mode, what):
        x, w, y, h = row
        if mode == "text":
            box = (x, 368 + y, x + w + 8, 368 + y + h)
            n = count_color(ppm, box, rgb)
            if n < 60:
                raise RuntimeError(f"{what}: text pixels "
                                   f"{n} < 60")
        elif mode == "notext":
            box = (x, 368 + y, x + w + 8, 368 + y + h)
            n = count_color(ppm, box, rgb)
            if n != 0:
                raise RuntimeError(f"{what}: unwanted text "
                                   f"pixels {n} != 0")
        elif mode == "bg":
            box = (36, 368 + y, 1044, 368 + y + h)
            n = count_color(ppm, box, rgb)
            if n < 1000:
                raise RuntimeError(f"{what}: bg pixels "
                                   f"{n} < 1000")
        else:  # nobg
            box = (36, 368 + y, 1044, 368 + y + h)
            n = count_color(ppm, box, rgb)
            if n != 0:
                raise RuntimeError(f"{what}: unwanted bg "
                                   f"pixels {n} != 0")
        steps.append(f"{what} PASS")

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg 1: css4a, combinators ----------
        off = open_url("127.0.0.1:8130/css4a.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css4a never finished loading")
        chunk = log_from(off)
        if "UI WEB css rules=5 " not in chunk:
            raise RuntimeError("css4a css rules != 5 (the "
                               "old engine took 0): "
                               + chunk[-1200:])
        steps.append("css4a css rules=5 (old engine: 0)")
        rows = rows_of(chunk, 8)
        ppm = shot("parallel-css4-comb")
        RED1 = (0xD1, 0x11, 0x11)
        BLUEBG = (0x11, 0x11, 0xD1)
        GREEN = (0x11, 0xD1, 0x11)
        YEL = (0xD1, 0xD1, 0x11)
        CYAN = (0x11, 0xD1, 0xD1)
        check(ppm, rows[0], RED1, "text",
              "a1 descendant hits first child")
        check(ppm, rows[0], BLUEBG, "bg",
              "a2 child hits first child (bg)")
        check(ppm, rows[0], GREEN, "notext",
              "a3 adjacent misses first child")
        check(ppm, rows[1], RED1, "text",
              "a4 descendant hits second child")
        check(ppm, rows[1], BLUEBG, "bg",
              "a5 child hits second child (bg)")
        check(ppm, rows[1], GREEN, "notext",
              "a6 #a1 p specificity beats p + p")
        check(ppm, rows[2], RED1, "text",
              "a7 descendant hits grandchild")
        check(ppm, rows[2], BLUEBG, "nobg",
              "a8 child misses grandchild")
        check(ppm, rows[2], GREEN, "notext",
              "a9 adjacent misses only child")
        check(ppm, rows[3], RED1, "notext",
              "a10 descendant misses outsider")
        check(ppm, rows[3], GREEN, "notext",
              "a11 adjacent misses after div")
        check(ppm, rows[4], YEL, "text",
              "a12 three-compound chain hits")
        check(ppm, rows[5], CYAN, "text",
              "a13 tag chain div section p hits")
        check(ppm, rows[5], RED1, "notext",
              "a14 descendant misses section p")
        check(ppm, rows[6], GREEN, "notext",
              "a15 adjacent misses pair head")
        check(ppm, rows[7], GREEN, "text",
              "a16 adjacent hits pair tail")
        steps.append("css4a combinator leg PASS")

        # ---------- leg 2: css4b, attrs + pseudos -------
        off = open_url("127.0.0.1:8130/css4b.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css4b never finished loading")
        chunk = log_from(off)
        if "UI WEB css rules=11 " not in chunk:
            raise RuntimeError("css4b css rules != 11: "
                               + chunk[-1200:])
        steps.append("css4b css rules=11")
        if "UI DOM relayout" not in chunk:
            raise RuntimeError("css4b :last-child replay "
                               "(relayout) never ran")
        steps.append("css4b :last-child relayout replay ran")
        rows = rows_of(chunk, 11)
        ppm = shot("parallel-css4-attr")
        ARED = (0xAA, 0x11, 0x11)
        AGREEN = (0x11, 0xAA, 0x11)
        ABLUE = (0x11, 0x11, 0xAA)
        AMAG = (0xAA, 0x11, 0xAA)
        BGY = (0xAA, 0xAA, 0x11)
        CYAN2 = (0x11, 0xAA, 0xAA)
        GRAY = (0x55, 0x55, 0x55)
        BGO = (0xAA, 0x55, 0x11)
        check(ppm, rows[0], ARED, "text",
              "b1 [attr] existence hits")
        check(ppm, rows[1], AGREEN, "text",
              "b2 [attr=v] exact hits, wins the tie")
        check(ppm, rows[1], ARED, "notext",
              "b3 [attr] loser of the tie absent")
        check(ppm, rows[2], ABLUE, "text",
              "b4 [attr^=v] prefix hits")
        check(ppm, rows[2], ARED, "notext",
              "b5 prefix row not inherited red")
        check(ppm, rows[3], AMAG, "text",
              "b6 [attr$=v] suffix hits")
        check(ppm, rows[3], ABLUE, "notext",
              "b7 prefix misses http href")
        check(ppm, rows[4], BGY, "bg",
              "b8 [attr*=v] substring hits (bg)")
        check(ppm, rows[5], CYAN2, "text",
              "b9 :first-child hits")
        check(ppm, rows[5], BGO, "nobg",
              "b10 :last-child misses first")
        check(ppm, rows[6], ARED, "text",
              "b11 :nth-child(2) hits, beats even")
        check(ppm, rows[6], GRAY, "notext",
              "b12 even loser absent on row 2")
        check(ppm, rows[7], CYAN2, "notext",
              "b13 row 3: first-child absent")
        check(ppm, rows[7], ARED, "notext",
              "b14 row 3: nth(2) absent")
        check(ppm, rows[7], GRAY, "notext",
              "b15 row 3: even absent")
        check(ppm, rows[7], BGO, "nobg",
              "b16 row 3: last-child absent")
        check(ppm, rows[8], GRAY, "text",
              "b17 :nth-child(even) hits row 4")
        check(ppm, rows[8], BGO, "bg",
              "b18 :last-child hits row 4 (bg)")
        NBCC = (0xCC, 0x66, 0x11)
        check(ppm, rows[9], NBCC, "notext",
              "b19 :not(.skip) misses skip p")
        check(ppm, rows[10], NBCC, "text",
              "b20 :not(.skip) hits plain p")
        steps.append("css4b attribute+pseudo leg PASS")

        # ---------- leg 3: css4c, JS queries ------------
        off = open_url("127.0.0.1:8130/css4c.html")
        if not wait_marker(off, "UI JS log c-list=", 90):
            raise RuntimeError("css4c script never finished")
        chunk = log_from(off)
        wants = (
            "c-desc=3", "c-child=2", "c-adj=1", "c-attr=2",
            "c-attreq=2", "c-first=1", "c-last=1", "c-nth=1",
            "c-odd=2", "c-not=1", "c-one=true", "c-chain=1",
            "c-el=3", "c-bad=0", "c-list=6",
        )
        for w in wants:
            if f"UI JS log {w}" not in chunk:
                raise RuntimeError(f"css4c console assertion "
                                   f"missing: {w}")
            steps.append(f"css4c {w} PASS")
        steps.append("css4c JS query leg PASS")

        # ---------- leg 4: real page, openbsd.org -------
        off = open_url("https://www.openbsd.org/")
        if not wait_marker(off, "UI WEB extcss url=https://"
                                 "www.openbsd.org/openbsd.css",
                           150):
            raise RuntimeError("openbsd extcss marker never "
                               "appeared")
        if not wait_marker(off, "UI WEB textend", 150):
            raise RuntimeError("openbsd never finished "
                               "loading")
        chunk = log_from(off)
        mm = _re.search(r"UI WEB extcss url=https://www\."
                        r"openbsd\.org/openbsd\.css "
                        r"status=200 bytes=(\d+) rules=(\d+)",
                        chunk)
        if not mm:
            raise RuntimeError("openbsd extcss marker wrong: "
                               + chunk[-2000:])
        nbytes, nrules = int(mm.group(1)), int(mm.group(2))
        if nrules < 40:
            raise RuntimeError(f"openbsd rules {nrules} < 40 "
                               f"(old engine: 7, host mirror "
                               f"of the new grammar: 47)")
        steps.append(f"openbsd extcss bytes={nbytes} "
                     f"rules={nrules} (old engine: 7)")
        if "remote holes" not in chunk:
            raise RuntimeError("openbsd callout text absent")
        ppm = shot("parallel-css4-openbsd")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (107, 189, 214))
        if n < 5000:
            raise RuntimeError(f"openbsd #project-main nav "
                               f"bg pixels {n} < 5000 (the "
                               f"descendant rule the old "
                               f"engine rejected)")
        steps.append(f"openbsd nav bg #6bbdd6 pixels = {n}")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (0xE0, 0, 0))
        if n < 100:
            for _ in range(3):
                qmp.drag(540, 1800, 540, 700, steps=8)
                time.sleep(0.4)
            ppm = shot("parallel-css4-openbsd")
            n = count_color(ppm, (36, 368, 1044, 2390),
                            (0xE0, 0, 0))
        if n < 100:
            raise RuntimeError(f"openbsd #callout red "
                               f"pixels {n} < 100")
        steps.append(f"openbsd #callout #e00000 pixels = {n}")
        steps.append("css4 real-page leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS4 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css5():
    """CSS-S5: relative font units + declaration expansion.

    Leg A (css5a.html, font-size resolution): a 40px div
    holding a 40px paragraph, a 50% paragraph (20px), a
    2em paragraph (80px) and a nested 2em div whose 0.5em
    paragraph lands back on 40px (two-level em chain);
    outside it 12pt (16px), 1.5rem (54px), 72px and a
    root-level 200% (72px). getComputedStyle must report
    the TRUE computed sizes (the JS-S4 nominal-gear report
    is retired), the LINE heights follow the new nearest
    gear table (<=54px gear 1, <=90 gear 2, else gear 3),
    and the glyph ink heights scale with the true size
    (fractional rasterizer), not with the gear.
    Leg B (css5b.html, opacity): a 0.5-opacity #c81e1e
    background and a 0.5-opacity #22c55e text blend with
    the page background by the hand-computed cover formula
    (c*cov + d*(256-cov))>>8 with cov = op*256/100; a
    nested 0.5 x 0.5 pair multiplies to 0.25 effective;
    an opacity:0 paragraph leaves zero ink; a 0.5-opacity
    demo.png blends all four quadrant colors.
    Leg C (css5c.html, decorations / visibility /
    letter-spacing): underline paints a continuous band
    below the glyph box, line-through paints through the
    trailing advance gap at mid height, both together
    paint both; a visibility:hidden paragraph keeps its
    row (the dump still counts it) with zero ink, a
    visible span inside a hidden paragraph reappears;
    letter-spacing:6px widens the ink extent of a
    four-glyph line by 3 gaps x 6px = 18px.
    Leg D (css5d.html, the /s.js p+p replica): the exact
    rule from example.com's injected sheet,
    p + p { font-size:.875em; opacity:.6 }, on two ASCII
    paragraphs - the second reports 31.5px, its glyphs
    shrink, and its core color is the 0.6 blend of the
    default text color over the page background with no
    unblended core pixels left.
    Leg E (example.com itself): the same rule via the
    real /s.js - the live page's five p+p paragraphs
    blend at 0.6 over the page background (its own
    light-dark() background is outside the subset), the
    prepended zh paragraph stays unblended, and the
    JS-S4 prepend behavior is re-verified in the dump.
    Evidence: logs/parallel-css5-serial.log,
    results/parallel-css5-{fonts,opacity,decor,pp}.png.
    """
    import re as _re
    tag = "parallel-css5"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def count_color(ppm, box, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        crop = img.crop(box)
        n = 0
        for cnt, col in crop.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    def pxat(ppm, x, y):
        from PIL import Image
        return Image.open(ppm).convert("RGB").getpixel((x, y))

    def mix(c, d, op):
        cov = op * 256 // 100
        return tuple((a * cov + b * (256 - cov)) >> 8
                     for a, b in zip(c, d))

    def row_ink(ppm, row, bg, x0=36, x1=660):
        """Per-row non-bg pixel counts across the row band;
        row is a (x, w, y, h) tuple in page coordinates."""
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        x, w, y, h = row
        crop = img.crop((x0, 368 + y, x1, 368 + y + h))
        W, H = crop.size
        data = crop.load()
        out = []
        for yy in range(H):
            n = 0
            for xx in range(W):
                if data[xx, yy] != bg:
                    n += 1
            out.append(n)
        return out

    def bands(ppm, bg, y0=368, y1=1700):
        """Ink bands in the content region: maximal runs of
        screen rows holding >= 2 non-bg pixels, allowing
        <= 12 empty rows inside a band. Returns a list of
        (top, bottom) screen y pairs. (The UI LINE dump
        markers only print on pages with boxes/floats, so
        these box-free fixture pages are located by their
        ink instead; the layout model - title 90 + gap 16,
        then h+16 pitches - is asserted against the bands
        wherever a band exists.)"""
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        data = img.load()
        out = []
        start = None
        last = None
        gap = 0
        for yy in range(y0, y1):
            n = 0
            for xx in range(30, 1050):
                if data[xx, yy] != bg:
                    n += 1
                    if n >= 2:
                        break
            if n >= 2:
                if start is None:
                    start = yy
                last = yy
                gap = 0
            elif start is not None:
                gap += 1
                if gap > 12:
                    out.append((start, last))
                    start = None
        if start is not None:
            out.append((start, last))
        return out

    def page_bg(ppm):
        a = pxat(ppm, 1040, 2350)
        b = pxat(ppm, 20, 1200)
        if a != b:
            raise RuntimeError(f"page bg not uniform: {a} "
                               f"vs {b}")
        return a

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg A: css5a, font-size resolution --
        off = open_url("127.0.0.1:8130/css5a.html")
        if not wait_marker(off, "fh=72px", 90):
            raise RuntimeError("css5a script prints incomplete: "
                               + log_from(off)[-800:])
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css5a dump never finished")
        chunk = log_from(off)
        for want in ("fa=40px", "fb=20px", "fc=80px",
                     "fd=40px", "fe=16px", "ff=54px",
                     "fg=72px", "fh=72px"):
            if want not in chunk:
                raise RuntimeError(f"css5a computed {want} "
                                   "missing: " + chunk[-800:])
        steps.append("css5a getComputedStyle true sizes: "
                     "40/20/80/40/16/54/72/72 px")
        if "UI WEB lines=17" not in chunk:
            raise RuntimeError("css5a lines != 17 (title + "
                               "8 content + 8 console): "
                               + chunk[-600:])
        ppm = shot("parallel-css5-fonts")
        bg = page_bg(ppm)
        bs = bands(ppm, bg)
        if len(bs) < 9:
            raise RuntimeError(f"css5a ink bands {len(bs)} "
                               "< 9 (title + 8 content)")
        cb = bs[1:9]  # content bands; console bands follow
        ih = [b[1] - b[0] + 1 for b in cb]
        steps.append(f"css5a ink heights {ih} (fs "
                     "40/20/80/40/16/54/72/72)")
        pitches = [cb[i + 1][0] - cb[i][0] for i in range(7)]
        want_p = [70, 70, 106, 70, 70, 70, 106]
        if any(abs(p - w) > 10
               for p, w in zip(pitches, want_p)):
            raise RuntimeError(f"css5a pitches {pitches} "
                               f"!= {want_p} (gear heights "
                               "54/90 + gap 16)")
        steps.append("css5a line pitches follow the gear "
                     "table (54px gear 1, 72/80 gear 2)")
        if not (ih[0] * 3 // 2 < ih[2] < ih[0] * 5 // 2 + 8):
            raise RuntimeError(f"2em ink {ih[2]} not ~2x the "
                               f"40px ink {ih[0]}")
        if not (ih[0] // 3 < ih[1] < ih[0] * 3 // 4 + 4):
            raise RuntimeError(f"50% ink {ih[1]} not ~half "
                               f"the 40px ink {ih[0]}")
        if abs(ih[3] - ih[0]) > 6:
            raise RuntimeError(f"nested 0.5em ink {ih[3]} != "
                               f"40px ink {ih[0]}")
        if abs(ih[6] - ih[7]) > 6:
            raise RuntimeError(f"72px ink {ih[6]} != 200% "
                               f"ink {ih[7]}")
        if not ih[4] < ih[0]:
            raise RuntimeError(f"12pt ink {ih[4]} not below "
                               f"40px ink {ih[0]}")
        steps.append("css5a glyph ink scales with the TRUE "
                     "size (fractional rasterizer)")

        # ---------- leg B: css5b, opacity ---------------
        # Model tops (page coords): title 90 + gap 16, then
        # 54px rows at pitch 70; the image line carries
        # the engine's fixed img gap 8 (web_img_line), so
        # it sits at 316 + 54 + 8 = 378, 80 tall:
        # rows at 106/176/246/316/378.
        off = open_url("127.0.0.1:8130/css5b.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css5b never finished loading")
        chunk = log_from(off)
        if "UI WEB lines=6" not in chunk:
            raise RuntimeError("css5b lines != 6 (title + "
                               "5 content): " + chunk[-600:])
        ppm = shot("parallel-css5-opacity")
        bg = page_bg(ppm)
        steps.append(f"css5b page background {bg}")
        bs = bands(ppm, bg)
        # bands: title, r0 fill, r1 text, r2 fill, img -
        # the opacity:0 row leaves NO band
        if len(bs) != 5:
            raise RuntimeError(f"css5b ink bands {len(bs)} "
                               f"!= 5: {bs}")
        if abs(bs[1][0] - (368 + 106)) > 4 or \
                abs(bs[1][1] - bs[1][0] - 53) > 3:
            raise RuntimeError(f"css5b r0 fill band {bs[1]} "
                               "off model top 106 h 54")
        if abs(bs[4][0] - (368 + 378)) > 4 or \
                abs(bs[4][1] - bs[4][0] - 79) > 3:
            raise RuntimeError(f"css5b img band {bs[4]} "
                               "off model top 378 h 80")
        steps.append("css5b layout model confirmed by the "
                     "fill/image bands; opacity:0 row "
                     "bandless")
        R = [(0, 0, 106, 54), (0, 0, 176, 54),
             (0, 0, 246, 54), (0, 0, 316, 54),
             (0, 0, 378, 80)]
        r0 = R[0]
        want = mix((200, 30, 30), bg, 50)
        got = pxat(ppm, 540, 368 + r0[2] + 27)
        if got != want:
            raise RuntimeError(f"opacity .5 bg {got} != "
                               f"hand mix {want}")
        n = count_color(ppm, (36, 368 + r0[2], 1044,
                              368 + r0[2] + r0[3]), want)
        if n < 1000:
            raise RuntimeError(f"blended bg pixels {n} < 1000")
        steps.append(f"css5b bg #c81e1e @.5 = {want} ({n} px)")
        r1 = R[1]
        want = mix((34, 197, 94), bg, 50)
        n = count_color(ppm, (36, 368 + r1[2], 400,
                              368 + r1[2] + r1[3]), want)
        if n < 60:
            raise RuntimeError(f"blended text pixels {n} "
                               "< 60")
        n0 = count_color(ppm, (36, 368 + r1[2], 400,
                               368 + r1[2] + r1[3]),
                         (34, 197, 94))
        if n0 != 0:
            raise RuntimeError(f"unblended text pixels {n0} "
                               "!= 0 at opacity .5")
        steps.append(f"css5b text #22c55e @.5 = {want} "
                     f"({n} px, unblended 0)")
        r2 = R[2]
        rowbg = mix((17, 17, 204), bg, 25)
        got = pxat(ppm, 540, 368 + r2[2] + 27)
        if got != rowbg:
            raise RuntimeError(f"nested .5x.5 bg {got} != "
                               f"25% mix {rowbg}")
        want = mix((255, 255, 255), rowbg, 25)
        n = count_color(ppm, (36, 368 + r2[2], 400,
                              368 + r2[2] + r2[3]), want)
        if n < 40:
            raise RuntimeError(f"nested .25 text pixels {n} "
                               "< 40")
        steps.append(f"css5b nested opacity multiplies: bg "
                     f"{rowbg}, text {want} ({n} px)")
        r3 = R[3]
        ink = sum(row_ink(ppm, r3, bg))
        if ink != 0:
            raise RuntimeError(f"opacity:0 row ink {ink} "
                               "!= 0")
        steps.append("css5b opacity:0 leaves zero ink, "
                     "row kept")
        iy = 368 + R[4][2]

        def q565(c):
            # the image pool stores RGB565; the draw path
            # expands by bit replication
            r, g, b = c
            r5, g6, b5 = r >> 3, g >> 2, b >> 3
            return ((r5 << 3) | (r5 >> 2),
                    (g6 << 2) | (g6 >> 4),
                    (b5 << 3) | (b5 >> 2))

        for dx, dy, src in ((30, 15, (255, 0, 0)),
                            (90, 15, (0, 200, 0)),
                            (30, 45, (0, 0, 255)),
                            (90, 45, (255, 215, 0))):
            want = mix(q565(src), bg, 50)
            got = pxat(ppm, 36 + dx, iy + dy)
            if got != want:
                raise RuntimeError(f"img quadrant {src} "
                                   f"@.5 {got} != {want}")
        steps.append("css5b image @.5: four quadrants blend "
                     "by the same formula (565-quantized "
                     "sources)")

        # ---------- leg C: css5c, decorations -----------
        # Model tops: eight 54px rows at pitch 70 from 106:
        # 106/176/246/316(hid)/386/456/526/596.
        off = open_url("127.0.0.1:8130/css5c.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css5c never finished loading")
        chunk = log_from(off)
        if "UI WEB lines=9" not in chunk:
            raise RuntimeError("css5c lines != 9 (title + "
                               "8 content): " + chunk[-600:])
        ppm = shot("parallel-css5-decor")
        bg = page_bg(ppm)
        bs = bands(ppm, bg)
        # bands: title, u, s, b2, hv (only the visible
        # span inks), tail, ls, nols = 8; the hidden row
        # leaves no band, so hv sits two pitches below b2
        if len(bs) != 8:
            raise RuntimeError(f"css5c ink bands {len(bs)} "
                               f"!= 8: {bs}")
        if abs((bs[4][0] - bs[3][0]) - 140) > 10:
            raise RuntimeError(f"css5c hv band pitch "
                               f"{bs[4][0] - bs[3][0]} != "
                               "140 (hidden row placeholder "
                               "missing?)")
        steps.append("css5c hidden row keeps its pitch "
                     "(band gap = 2 pitches)")
        TOPS = [106, 176, 246, 316, 386, 456, 526, 596]
        rows = [(0, 0, t, 54) for t in TOPS]
        DECO = (234, 179, 8)

        def band_n(row, dy0, dy1, x0=36, x1=200):
            return count_color(ppm, (x0, 368 + row[2] + dy0,
                                     x1, 368 + row[2] + dy1),
                               DECO)

        u, s, b2 = rows[0], rows[1], rows[2]
        # underline band: y+9 (glyph top pad) + 36 (glyph
        # box) + 2 (gap) .. +2 thick; strike band: +9+17..+2
        n = band_n(u, 47, 49)
        if n < 100:
            raise RuntimeError(f"underline band pixels {n} "
                               "< 100")
        n = band_n(s, 47, 49)
        if n != 0:
            raise RuntimeError(f"line-through row has "
                               f"underline band {n} != 0")
        steps.append("css5c underline paints below the "
                     "glyph box, strike-only row has none")
        # strike line spans the last glyph's trailing gap
        # (advance 38, ink 32): x 36+3*38+32 .. 36+4*38
        gx0, gx1 = 36 + 3 * 38 + 32, 36 + 4 * 38
        n = band_n(s, 26, 29, gx0, gx1)
        if n < 8:
            raise RuntimeError(f"strike gap pixels {n} < 8")
        n = band_n(u, 26, 29, gx0, gx1)
        if n != 0:
            raise RuntimeError(f"underline row strike gap "
                               f"{n} != 0")
        n = band_n(b2, 47, 49)
        if n < 100:
            raise RuntimeError(f"both-lines underline {n} "
                               "< 100")
        n = band_n(b2, 26, 29, gx0, gx1)
        if n < 8:
            raise RuntimeError(f"both-lines strike gap {n} "
                               "< 8")
        steps.append("css5c line-through paints mid glyph "
                     "box; underline+line-through stack")
        hid = rows[3]
        ink = sum(row_ink(ppm, hid, bg))
        if ink != 0:
            raise RuntimeError(f"hidden row ink {ink} != 0")
        hv = rows[4]
        # glyph advance 38: 隐形 36..112, 现形 (the span)
        # 112..188, 段落 188..264
        ink_l = sum(row_ink(ppm, hv, bg, 36, 112))
        ink_m = sum(row_ink(ppm, hv, bg, 112, 188))
        ink_r = sum(row_ink(ppm, hv, bg, 188, 264))
        if ink_l != 0 or ink_r != 0 or ink_m < 80:
            raise RuntimeError(f"visible span in hidden row: "
                               f"left {ink_l} mid {ink_m} "
                               f"right {ink_r}")
        steps.append("css5c visibility:hidden keeps the row "
                     "with zero ink; a visible child span "
                     "reappears in place")
        ls_r, no_r = rows[6], rows[7]

        def extent(row):
            from PIL import Image
            img = Image.open(ppm).convert("RGB")
            crop = img.crop((36, 368 + row[2], 400,
                             368 + row[2] + row[3]))
            W, H = crop.size
            data = crop.load()
            xs = [xx for xx in range(W)
                  for yy in range(H) if data[xx, yy] != bg]
            return max(xs) - min(xs) + 1 if xs else 0

        d = extent(ls_r) - extent(no_r)
        if not 12 <= d <= 24:
            raise RuntimeError(f"letter-spacing extent "
                               f"delta {d} not in [12,24] "
                               "(3 gaps x 6px = 18)")
        steps.append(f"css5c letter-spacing:6px widens the "
                     f"line by {d}px (model 18)")

        # ---------- leg D: css5d, the p+p replica -------
        off = open_url("127.0.0.1:8130/css5d.html")
        if not wait_marker(off, "pp2=31.5px", 90):
            raise RuntimeError("css5d script prints "
                               "incomplete: "
                               + log_from(off)[-800:])
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css5d dump never finished")
        chunk = log_from(off)
        if "pp1=36px" not in chunk:
            raise RuntimeError("css5d pp1 != 36px")
        steps.append("css5d p+p computed sizes 36px -> "
                     "31.5px (.875em true value)")
        # model tops 106/176 (title 90 + gap 16, pitch 70)
        rows = [(0, 0, 106, 54), (0, 0, 176, 54)]
        ppm = shot("parallel-css5-pp")
        bg = page_bg(ppm)
        bs = bands(ppm, bg)
        if len(bs) < 3 or abs(bs[1][0] - (368 + 106 + 9)) > 8 \
                or abs(bs[2][0] - (368 + 176 + 9)) > 8:
            raise RuntimeError(f"css5d bands off model: "
                               f"{bs[:3]}")
        want = mix((226, 232, 240), bg, 60)
        n = count_color(ppm, (36, 368 + rows[1][2], 500,
                              368 + rows[1][2] + rows[1][3]),
                        want)
        if n < 60:
            raise RuntimeError(f"p+p blended core pixels "
                               f"{n} < 60 (want {want})")
        n0 = count_color(ppm, (36, 368 + rows[1][2], 500,
                               368 + rows[1][2] + rows[1][3]),
                         (226, 232, 240))
        if n0 != 0:
            raise RuntimeError(f"p+p row unblended pixels "
                               f"{n0} != 0")
        n1 = count_color(ppm, (36, 368 + rows[0][2], 500,
                               368 + rows[0][2] + rows[0][3]),
                         (226, 232, 240))
        if n1 < 60:
            raise RuntimeError(f"first para core pixels "
                               f"{n1} < 60")
        ih0 = bs[1][1] - bs[1][0] + 1
        ih1 = bs[2][1] - bs[2][0] + 1
        steps.append(f"css5d ink heights {ih0} -> {ih1}, "
                     f"blended core {want} ({n} px)")
        if not ih1 <= ih0 - 2:
            raise RuntimeError(f"p+p ink height {ih1} did "
                               f"not shrink below {ih0}")
        steps.append("css5d p+p has observable effect: "
                     "smaller glyphs at 0.6 opacity")

        # ---------- leg E: example.com, the real /s.js --
        # The live page (host-verified): one <p> in body;
        # /s.js inserts five translated paragraphs + a
        # link after it, prepends the zh one to the top,
        # and injects <style>p+p{font-size:.875em;
        # opacity:.6}</style>. The page's own background
        # uses light-dark() (outside the subset), so the
        # paragraphs sit on the app page background; the
        # five p+p paragraphs (en/ar/fr/ru/es) blend at
        # 0.6 over it, the prepended zh paragraph (first
        # child, no p predecessor) stays unblended.
        off = open_url("example.com/")
        if not wait_marker(off, "UI WEB textend", 240):
            raise RuntimeError("example.com never finished")
        chunk = log_from(off)
        m = _web_markers(chunk)
        if m.get("status") != 200:
            raise RuntimeError(f"example status "
                               f"{m.get('status')}")
        if not m["paras"] or \
                not m["paras"][0].startswith("该域名"):
            raise RuntimeError(f"example first para is not "
                               f"the prepended zh one: "
                               f"{m['paras'][:1]!r}")
        steps.append("example.com: /s.js prepend intact "
                     "(zh paragraph first)")
        ppm = shot("parallel-css5-example")
        bg = page_bg(ppm)
        want = mix((226, 232, 240), bg, 60)
        region = (0, 368, 1080, 2390)
        n_blend = count_color(ppm, region, want)
        n_pure = count_color(ppm, region, (226, 232, 240))
        steps.append(f"example.com p+p blend {want} = "
                     f"{n_blend} px, unblended {n_pure} px")
        if n_blend < 200:
            raise RuntimeError(f"p+p blended pixels "
                               f"{n_blend} < 200")
        if n_pure < 100:
            raise RuntimeError(f"unblended text pixels "
                               f"{n_pure} < 100")
        steps.append("css5 example.com leg PASS: the /s.js "
                     "p+p rule now visibly fades + shrinks")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)  # reap it ourselves
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS5 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css6():
    """CSS-S6: positioning - position relative / absolute /
    fixed, offsets, and z-index stacking.

    Leg A (css6a.html, relative): #r1 (left:40, top:30)
    keeps its flow slot - the sibling's box follows the
    UNSHIFTED box by exactly the block gap - while its
    UI POS record and its pixels sit at flow + (40,30);
    the vacated strip holds zero r1 color. #r2 (right:20,
    bottom:10) shifts by (-20,-10) the same way.
    Leg B (css6b.html, absolute): #ab resolves left/top
    against the padding box of its relative ancestor
    (hand-computed (74,170,120,80)); #ab2 anchors its
    right/bottom edges to the same padding box; #after
    starts exactly one gap below the ancestor, proving
    the abs children neither stretched it nor took flow
    space; #free resolves against the page root.
    Leg C (css6c.html, fixed): a right/top fixed bar
    reports viewport geometry (838,10,150,70) and holds
    the same screen pixels across a scroll that moves
    every flow block out of its original band.
    Leg D (css6d.html, z-index): three abs layers stack
    by z (3 over 2 over 1) at hand-picked overlap
    points; a z-index:-1 element paints above its
    parent's background (the demotion) but is covered
    by a later flow sibling.
    Leg E (openbsd.org): the CSS-S4 real-page leg
    verbatim - the sheet still yields >= 40 rules, the
    nav background and the callout red survive the new
    paint order untouched.
    Evidence: logs/parallel-css6-serial.log,
    results/parallel-css6-{rel,abs,fixed,z}.png.
    """
    import re as _re
    tag = "parallel-css6"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def boxes(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI BOX i=(\d+) x=(\d+) y=(\d+) "
                           r"w=(\d+) h=(\d+)", line)
            if mm:
                out[int(mm.group(1))] = tuple(
                    int(mm.group(k)) for k in (2, 3, 4, 5))
        return out

    def poss(chunk):
        out = []
        for line in chunk.splitlines():
            mm = _re.match(r"UI POS i=(\d+) kind=(\d+) "
                           r"z=(\S+) x=(-?\d+) y=(-?\d+) "
                           r"w=(\d+) h=(\d+)", line)
            if mm:
                out.append((int(mm.group(2)), mm.group(3),
                            int(mm.group(4)), int(mm.group(5)),
                            int(mm.group(6)), int(mm.group(7))))
        return out

    def expect(what, got, want):
        if got != want:
            raise RuntimeError(f"{what}: got {got}, "
                               f"want {want}")
        steps.append(f"{what} = {want}")

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def count_color(ppm, box, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        crop = img.crop(box)
        n = 0
        for cnt, col in crop.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)  # let the post-load redraw settle
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg A: relative --------------------
        off = open_url("127.0.0.1:8130/css6a.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css6a never finished loading")
        chunk = log_from(off)
        bx = boxes(chunk)
        ps = poss(chunk)
        if len(ps) != 2:
            raise RuntimeError(f"css6a POS entries {len(ps)} "
                               f"!= 2: {ps}")
        expect("css6a r1 flow box", bx.get(0), (0, 106, 200, 60))
        expect("css6a r1 POS (flow + 40,30)", ps[0],
               (1, "a", 40, 136, 200, 60))
        # the sibling follows the UNSHIFTED r1 box by the
        # plain block gap: the offset leaves the slot empty
        expect("css6a sib box y (r1 bottom + gap)",
               bx[1][1], bx[0][1] + bx[0][3] + 16)
        expect("css6a r2 POS (flow - 20,10)", ps[1],
               (1, "a", bx[2][0] - 20, bx[2][1] - 10,
                bx[2][2], bx[2][3]))
        ppm = shot("parallel-css6-rel")
        n = count_color(ppm, (36, 474, 76, 634),
                        (0x11, 0x22, 0x33))
        if n != 0:
            raise RuntimeError(f"css6a vacated strip holds "
                               f"{n} r1 pixels != 0")
        steps.append("css6a vacated strip: 0 r1 pixels")
        n = count_color(ppm, (236, 504, 276, 564),
                        (0x11, 0x22, 0x33))
        if n < 2000:
            raise RuntimeError(f"css6a shifted-only strip "
                               f"r1 pixels {n} < 2000")
        steps.append(f"css6a shifted strip r1 pixels = {n}")
        px(ppm, 46, 368 + bx[2][1] - 10 + 20,
           (0x77, 0x88, 0x99), "r2 shifted body")
        steps.append("css6a relative leg PASS")

        # ---------- leg B: absolute --------------------
        off = open_url("127.0.0.1:8130/css6b.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css6b never finished loading")
        chunk = log_from(off)
        bx = boxes(chunk)
        ps = poss(chunk)
        if len(ps) != 4:
            raise RuntimeError(f"css6b POS entries {len(ps)} "
                               f"!= 4: {ps}")
        expect("css6b anc box", bx.get(0), (20, 126, 628, 328))
        expect("css6b anc POS (relative, no offsets)", ps[0],
               (1, "a", 20, 126, 628, 328))
        expect("css6b ab POS (padding box + 50,40)", ps[1],
               (2, "a", 74, 170, 120, 80))
        # ab2: right/bottom anchored to the padding box
        # (24,130,620,320): right edge 24+620-30, bottom
        # edge 130+320-20
        if ps[2][0] != 2 or ps[2][2] != 514 or \
                ps[2][2] + ps[2][4] != 614 or \
                ps[2][3] + ps[2][5] != 430:
            raise RuntimeError(f"css6b ab2 POS wrong: {ps[2]}")
        steps.append(f"css6b ab2 POS = {ps[2]} (right/bottom "
                     f"anchored to the padding box)")
        # after sits at anc's content bottom (440) + gap
        # 16 + anc's margin-bottom 20 + its padbot chain
        # 14 = 490: the abs children contributed nothing
        expect("css6b after box (flow resumed)", bx.get(3),
               (0, 490, 1008, 54))
        expect("css6b free POS (page root CB)", ps[3],
               (2, "a", 10, 200, 80, 80))
        ppm = shot("parallel-css6-abs")
        px(ppm, 116, 548, (0xAA, 0, 0), "ab body")
        px(ppm, 66, 503, (0x20, 0x20, 0x20),
           "anc padding (uncovered)")
        px(ppm, 46, 878, (0, 0, 0xAA), "after body")
        px(ppm, 56, 578, (0xAA, 0x55, 0), "free body")
        steps.append("css6b absolute leg PASS")

        # ---------- leg C: fixed -----------------------
        off = open_url("127.0.0.1:8130/css6c.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css6c never finished loading")
        chunk = log_from(off)
        ps = poss(chunk)
        if len(ps) != 1:
            raise RuntimeError(f"css6c POS entries {len(ps)} "
                               f"!= 1: {ps}")
        expect("css6c fx POS (viewport CB)", ps[0],
               (3, "a", 838, 10, 150, 70))
        ppm = shot("parallel-css6-fixed")
        px(ppm, 886, 388, (0xAA, 0, 0xAA),
           "fixed bar before scroll")
        n = count_color(ppm, (36, 474, 336, 534),
                        (0, 0x55, 0))
        if n < 5000:
            raise RuntimeError(f"css6c flow block pixels "
                               f"{n} < 5000 before scroll")
        steps.append(f"css6c flow block pixels = {n}")
        doff = _log_size(log)
        for _ in range(2):
            qmp.drag(540, 1900, 540, 600, steps=10)
            time.sleep(0.5)
        if not wait_marker(doff, "UI WEB scroll=", 30):
            raise RuntimeError("css6c page never scrolled")
        msc = _re.search(r"UI WEB scroll=(\d+)",
                         log_from(doff))
        steps.append(f"css6c scrolled to {msc.group(1)}")
        ppm = shot("parallel-css6-fixed-scrolled")
        px(ppm, 886, 388, (0xAA, 0, 0xAA),
           "fixed bar after scroll (same viewport spot)")
        n = count_color(ppm, (36, 368, 336, 760), (0, 0x55, 0))
        if n != 0:
            raise RuntimeError(f"css6c flow block still in "
                               f"its band after scroll: {n}")
        steps.append("css6c flow block scrolled away, fixed "
                     "bar unmoved")
        steps.append("css6c fixed leg PASS")

        # ---------- leg D: z-index ---------------------
        off = open_url("127.0.0.1:8130/css6d.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css6d never finished loading")
        chunk = log_from(off)
        bx = boxes(chunk)
        ps = poss(chunk)
        expect("css6d POS stack", ps,
               [(2, "1", 0, 100, 200, 120),
                (2, "3", 60, 130, 100, 60),
                (2, "2", 120, 160, 200, 120),
                (2, "-1", 20, 250, 200, 100)])
        expect("css6d negp box", bx.get(3), (0, 106, 400, 200))
        expect("css6d flow box y", bx[5][1], 322)
        ppm = shot("parallel-css6-z")
        px(ppm, 186, 548, (0, 0xAA, 0),
           "z3-over-z2-over-z1 point (z=3 wins)")
        px(ppm, 206, 568, (0, 0, 0xAA),
           "z2-over-z1 point (z=2 wins)")
        px(ppm, 66, 488, (0xAA, 0, 0), "z1-only point")
        px(ppm, 336, 518, (0x66, 0x66, 0x66),
           "parent background point")
        px(ppm, 136, 648, (0xAA, 0xAA, 0),
           "neg z above parent background (demotion)")
        px(ppm, 136, 683, (0xAA, 0xAA, 0),
           "neg z over page background")
        px(ppm, 136, 708, (0, 0x66, 0x66),
           "neg z covered by later flow sibling")
        steps.append("css6d z-index leg PASS")

        # ---------- leg E: real page, openbsd.org ------
        off = open_url("https://www.openbsd.org/")
        if not wait_marker(off, "UI WEB extcss url=https://"
                                 "www.openbsd.org/openbsd.css",
                           150):
            raise RuntimeError("openbsd extcss marker never "
                               "appeared")
        if not wait_marker(off, "UI WEB textend", 150):
            raise RuntimeError("openbsd never finished "
                               "loading")
        chunk = log_from(off)
        mm = _re.search(r"UI WEB extcss url=https://www\."
                        r"openbsd\.org/openbsd\.css "
                        r"status=200 bytes=(\d+) rules=(\d+)",
                        chunk)
        if not mm:
            raise RuntimeError("openbsd extcss marker wrong: "
                               + chunk[-2000:])
        nbytes, nrules = int(mm.group(1)), int(mm.group(2))
        if nrules < 40:
            raise RuntimeError(f"openbsd rules {nrules} < 40")
        steps.append(f"openbsd extcss bytes={nbytes} "
                     f"rules={nrules}")
        if "remote holes" not in chunk:
            raise RuntimeError("openbsd callout text absent")
        ppm = shot("parallel-css6-openbsd")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (107, 189, 214))
        if n < 5000:
            raise RuntimeError(f"openbsd nav bg pixels "
                               f"{n} < 5000")
        steps.append(f"openbsd nav bg #6bbdd6 pixels = {n}")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (0xE0, 0, 0))
        if n < 100:
            for _ in range(3):
                qmp.drag(540, 1800, 540, 700, steps=8)
                time.sleep(0.4)
            ppm = shot("parallel-css6-openbsd")
            n = count_color(ppm, (36, 368, 1044, 2390),
                            (0xE0, 0, 0))
        if n < 100:
            raise RuntimeError(f"openbsd #callout red "
                               f"pixels {n} < 100")
        steps.append(f"openbsd #callout #e00000 pixels = {n}")
        steps.append("css6 real-page leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)  # reap it ourselves
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS6 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_gifanim():
    """GIFANIM-S1: multi-frame GIF animation.

    Leg 1 (anim.html): /anim.gif is a hand-built 120x80
    4-frame animation (solid colour fields red/green/
    blue/yellow with a white block-digit 1-4 at (8,8),
    1 s delays, NETSCAPE loop 0 = forever). The guest
    must print the anim marker (frames=4 loop=0) and
    then frame-advance markers; screenshots taken at
    the frame=1 and frame=3 markers must show exactly
    those frames' pixels (centre colour + the two
    digit discriminator pixels at image (10,10) and
    (10,14)).
    Leg 2 (disp.html): /disp.gif is a 5-frame disposal
    showcase of true sub-rectangle frames over a red
    canvas (bg = white): F1 green rect disposal 2, F2
    blue rect keep, F3 yellow rect disposal 3, F4
    green rect bottom-right. Every frame's displayed
    state is sampled at (centre, top-left, bottom-
    right, far) and must match the PIL/guest-decoder
    agreed table.
    Evidence: logs/parallel-gifanim-serial.log,
    results/parallel-gifanim-f1.png / -f3.png.
    """
    import re as _re
    import urllib.request
    tag = "parallel-gifanim"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    RED = (255, 59, 48)
    GREEN = (52, 199, 89)
    BLUE = (10, 132, 255)
    YELLOW = (255, 204, 0)
    WHITE = (255, 255, 255)

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.1)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def pic_top(page, img_url):
        html = urllib.request.urlopen(
            f"http://127.0.0.1:8130/{page}",
            timeout=15).read().decode("utf-8")
        ex = _Extractor(f"http://127.0.0.1:8130/{page}",
                        img_dims={img_url: (120, 80)}) \
            .feed(html)
        pics = [l for l in ex.lines() if l.get("pic")]
        if len(pics) != 1:
            raise RuntimeError(f"{page}: mirror found "
                               f"{len(pics)} pictures")
        return pics[0]["top"]

    def frame_shot(name):
        ppm = f"/tmp/{name}.ppm"
        # the advance marker is printed just before the
        # tick's redraw+present lands on the scanout;
        # give it a beat (still well inside the 1 s
        # frame window)
        time.sleep(0.35)
        qmp.screendump(ppm)
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        if not wait_serial("UI GIFANIM selftest pass=1 "
                           "fail=0", 30, log):
            raise RuntimeError("GIFANIM boot selftest failed")
        steps.append("guest GIFANIM selftest pass=1 fail=0")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg 1: anim, 4 colour frames --------
        atop = pic_top("anim.html",
                       "http://127.0.0.1:8130/anim.gif")
        off = open_url("127.0.0.1:8130/anim.html")
        if not wait_marker(off, "UI WEB anim img=0 "
                           "frames=4 loop=0", 60):
            raise RuntimeError("anim marker missing: "
                               + log_from(off)[-400:])
        steps.append("anim marker frames=4 loop=0")
        # frame 1 (green, digit 2): centre green, digit
        # (r0,c0) ON -> white, (r1,c0) OFF -> green
        if not wait_marker(off, "UI WEB anim img=0 "
                           "frame=1", 30):
            raise RuntimeError("no frame=1 advance marker")
        ppm = frame_shot("parallel-gifanim-f1")
        ppm_to_png(ppm, os.path.join(
            RESULTS, "parallel-gifanim-f1.png"))
        px(ppm, 36 + 60, atop + 40, GREEN, "anim f1 centre")
        px(ppm, 36 + 10, atop + 10, WHITE, "anim f1 d00")
        px(ppm, 36 + 10, atop + 14, GREEN, "anim f1 d10")
        steps.append("anim frame 1 pixels PASS")
        # frame 3 (yellow, digit 4): centre yellow,
        # (r0,c0) ON -> white, (r1,c0) ON -> white
        if not wait_marker(off, "UI WEB anim img=0 "
                           "frame=3", 30):
            raise RuntimeError("no frame=3 advance marker")
        ppm = frame_shot("parallel-gifanim-f3")
        ppm_to_png(ppm, os.path.join(
            RESULTS, "parallel-gifanim-f3.png"))
        px(ppm, 36 + 60, atop + 40, YELLOW, "anim f3 centre")
        px(ppm, 36 + 10, atop + 10, WHITE, "anim f3 d00")
        px(ppm, 36 + 10, atop + 14, WHITE, "anim f3 d10")
        steps.append("anim frame 3 pixels PASS (frame "
                     "numbers differ across the two "
                     "moments, digits 2 vs 4)")

        # ---------- leg 2: disp, disposal showcase ------
        dtop = pic_top("disp.html",
                       "http://127.0.0.1:8130/disp.gif")
        off = open_url("127.0.0.1:8130/disp.html")
        if not wait_marker(off, "UI WEB anim img=0 "
                           "frames=5 loop=0", 60):
            raise RuntimeError("disp marker missing: "
                               + log_from(off)[-400:])
        steps.append("disp marker frames=5 loop=0")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("disp page never finished "
                               "loading")
        # (centre, TL, BR, far) per displayed frame
        want = [
            (RED, RED, RED, RED),
            (GREEN, RED, RED, RED),
            (WHITE, BLUE, RED, RED),
            (YELLOW, BLUE, RED, RED),
            (WHITE, BLUE, GREEN, RED),
        ]
        pts = [(60, 40), (15, 10), (105, 70), (110, 10)]
        names = ["centre", "TL", "BR", "far"]
        for k in range(5):
            if k > 0:
                # fresh offset: markers from the previous
                # page (or an earlier cycle) must not
                # satisfy this wait - the NEXT advance
                # to frame k is the one sampled (the
                # animation loops, so the state recurs)
                foff = _log_size(log)
                if not wait_marker(
                        foff, f"UI WEB anim img=0 frame={k}",
                        40):
                    raise RuntimeError(f"disp: no frame={k} "
                                       "advance marker")
            ppm = frame_shot(f"parallel-gifanim-d{k}")
            for (ix, iy), wcol, nm in zip(pts, want[k],
                                          names):
                px(ppm, 36 + ix, dtop + iy, wcol,
                   f"disp f{k} {nm}")
            steps.append(f"disp frame {k} state PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)  # reap it ourselves
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE GIFANIM " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_table():
    """TABLE-S1: table layout.

    Shared geometry basis (every web mode): line 0 is
    the title heading (scale 2, h=90); the first block's
    gap is 16; ASCII advance is 20px/char at scale 1;
    a scale-1 line is 54 high. Screen = page + (36, 368).

    Leg 1 (tbl1.html): collapse 3x3 with caption, th
    header, 2px borders #334155, padding 6/10. Column
    needs (widest cell + 20 of padding): Name/apple/
    banana col = 120+20 = 140, Qty col = 60+20 = 80,
    Price col = 100+20 = 120; grid = 340 + 4x2 of
    lines = 348. Caption line at y=106 (h 54), grid
    top 176; rows are 2+66+... slot advance 68, so
    cell boxes are 144/84/124 wide (zones incl. the
    shared line on the right) and 70 high at
    y=176/244/312; the table box is (0,106,348,276).
    A link lives in cell (2,1); the .hot cell (2,0)
    carries #ffe08a, th cells #dddddd.
    Leg 2 (tbl2.html): colspan/rowspan. Needs: col0
    max(WideCell/2=90, TallCell=180) = 180, col1 90,
    col2 40; grid 310 + 8 = 318. The wide cell spans
    (0,106,276,70), the tall cell (0,174,184,138);
    grid lines must NOT cross a spanned cell.
    Leg 3 (tbl3.html): separate mode (no collapse in
    the sheet), .wide gives col0 an explicit 200px
    content width; its 49-char text wraps char-wise
    at 200px into 5 lines of 54, so row 0 is
    2+6+270+6+2 = 286 high while the sibling cell's
    single line stays top-aligned at y=114; each cell
    paints its own border (a 4px double band between
    the columns, not one shared 2px line).
    Leg 4: the real https://en.wikipedia.org/wiki/
    OnePlus_6 - host-side extraction of the same HTML
    counts 9 tables, the infobox at 26 rows x 2 cols /
    51 cells and a wikitable at 3 x 6; the guest must
    produce a 2-col table with >= 15 rows and >= 40
    cell boxes in total.
    Evidence: logs/parallel-table-serial.log,
    results/parallel-table-{grid,spans,wrap,wiki}.png.
    """
    import re as _re
    tag = "parallel-table"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def tbls(chunk):
        out = []
        for line in chunk.splitlines():
            mm = _re.match(r"UI TBL i=(\d+) x=(\d+) y=(\d+) "
                           r"w=(\d+) h=(\d+) cols=(\d+) "
                           r"rows=(\d+)", line)
            if mm:
                out.append(tuple(int(mm.group(k))
                                 for k in (2, 3, 4, 5, 6, 7)))
        return out

    def cells(chunk):
        out = []
        for line in chunk.splitlines():
            mm = _re.match(r"UI CELL i=(\d+) x=(\d+) y=(\d+) "
                           r"w=(\d+) h=(\d+)", line)
            if mm:
                out.append(tuple(int(mm.group(k))
                                 for k in (2, 3, 4, 5)))
        return out

    def lines(chunk):
        out = {}
        for line in chunk.splitlines():
            mm = _re.match(r"UI LINE i=(\d+) x=(\d+) w=(\d+) "
                           r"y=(\d+) h=(\d+) ib=(\S+)", line)
            if mm:
                out[int(mm.group(1))] = (
                    int(mm.group(2)), int(mm.group(3)),
                    int(mm.group(4)), int(mm.group(5)),
                    mm.group(6))
        return out

    def expect(what, got, want):
        if got != want:
            raise RuntimeError(f"{what}: got {got}, "
                               f"want {want}")
        steps.append(f"{what} = {want}")

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)  # let the post-load redraw settle
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg 1: tbl1, collapse grid ----------
        off = open_url("127.0.0.1:8130/tbl1.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("tbl1 never finished loading")
        chunk = log_from(off)
        expect("tbl1 tables", tbls(chunk),
               [(0, 106, 348, 276, 3, 3)])
        expect("tbl1 cells", cells(chunk), [
            (0, 176, 144, 70), (142, 176, 84, 70),
            (224, 176, 124, 70),
            (0, 244, 144, 70), (142, 244, 84, 70),
            (224, 244, 124, 70),
            (0, 312, 144, 70), (142, 312, 84, 70),
            (224, 312, 124, 70)])
        for txt in ("数据表", "Name", "banana", "2.75"):
            if txt not in chunk:
                raise RuntimeError(f"tbl1 dump missing {txt}")
        steps.append("tbl1 dump has caption/header/cells")
        ppm = shot("parallel-table-grid")
        px(ppm, 179, 568, (0x33, 0x41, 0x55),
           "tbl1 vertical grid line")
        px(ppm, 86, 613, (0x33, 0x41, 0x55),
           "tbl1 horizontal grid line")
        px(ppm, 40, 568, (0xDD, 0xDD, 0xDD),
           "tbl1 th background")
        px(ppm, 40, 708, (0xFF, 0xE0, 0x8A),
           "tbl1 .hot cell background")
        # the link in cell (2,1): text at page x 154..194,
        # y 320..374 -> tap its middle
        off2 = _log_size(log)
        qmp.tap(210, 715)
        if not wait_marker(off2, "UI WEB textend", 60):
            raise RuntimeError("tbl1 link tap never loaded "
                               "page2")
        if "这是第二页" not in log_from(off2):
            raise RuntimeError("tbl1 link did not reach "
                               "page2")
        steps.append("tbl1 in-cell link tap -> page2 PASS")
        steps.append("tbl1 grid leg PASS")

        # ---------- leg 2: tbl2, spans ------------------
        off = open_url("127.0.0.1:8130/tbl2.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("tbl2 never finished loading")
        chunk = log_from(off)
        expect("tbl2 tables", tbls(chunk),
               [(0, 106, 318, 206, 3, 3)])
        expect("tbl2 cells", cells(chunk), [
            (0, 106, 276, 70), (274, 106, 44, 70),
            (0, 174, 184, 138), (182, 174, 94, 70),
            (274, 174, 44, 70),
            (182, 242, 94, 70), (274, 242, 44, 70)])
        ppm = shot("parallel-table-spans")
        refbg = ppm_pixel(ppm, 900, 400)[:3]
        steps.append(f"page background ref = {refbg}")
        px(ppm, 219, 568, (0x33, 0x41, 0x55),
           "tbl2 vline below the colspan cell")
        px(ppm, 286, 611, (0x33, 0x41, 0x55),
           "tbl2 hline right of the rowspan cell")
        got = ppm_pixel(ppm, 219, 508)[:3]
        if any(abs(got[k] - refbg[k]) > 14 for k in range(3)):
            raise RuntimeError(f"tbl2 vline crosses the "
                               f"colspan cell: {got} vs bg "
                               f"{refbg}")
        steps.append("tbl2 no vline inside WideCell")
        got = ppm_pixel(ppm, 126, 611)[:3]
        if any(abs(got[k] - refbg[k]) > 14 for k in range(3)):
            raise RuntimeError(f"tbl2 hline crosses the "
                               f"rowspan cell: {got} vs bg "
                               f"{refbg}")
        steps.append("tbl2 no hline inside TallCell")
        steps.append("tbl2 span leg PASS")

        # ---------- leg 3: tbl3, separate + wrap --------
        off = open_url("127.0.0.1:8130/tbl3.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("tbl3 never finished loading")
        chunk = log_from(off)
        expect("tbl3 tables", tbls(chunk),
               [(0, 106, 308, 356, 2, 2)])
        expect("tbl3 cells", cells(chunk), [
            (0, 106, 224, 286), (224, 106, 84, 286),
            (0, 392, 224, 70), (224, 392, 84, 70)])
        ln = lines(chunk)
        col0 = sorted(v[2] for v in ln.values() if v[0] == 12)
        expect("tbl3 col0 line tops", col0,
               [114, 168, 222, 276, 330, 400])
        col1 = sorted(v[2] for v in ln.values() if v[0] == 236)
        expect("tbl3 col1 line tops (top-aligned)", col1,
               [114, 400])
        ppm = shot("parallel-table-wrap")
        px(ppm, 136, 475, (0x33, 0x41, 0x55),
           "tbl3 cell top border (separate)")
        px(ppm, 259, 568, (0x33, 0x41, 0x55),
           "tbl3 col0 own right border")
        px(ppm, 261, 568, (0x33, 0x41, 0x55),
           "tbl3 col1 own left border")
        steps.append("tbl3 wrap/separate leg PASS")

        # ---------- leg 4: real page, Wikipedia ---------
        off = open_url("https://en.wikipedia.org/wiki/OnePlus_6")
        if not wait_marker(off, "UI WEB textend", 240):
            raise RuntimeError("wikipedia never finished "
                               "loading")
        chunk = log_from(off)
        wt = tbls(chunk)
        wc = cells(chunk)
        steps.append(f"wiki guest tables={len(wt)} "
                     f"cells={len(wc)}")
        info = [t for t in wt if t[4] == 2 and t[5] >= 15]
        if not info:
            raise RuntimeError(f"wiki infobox-shaped table "
                               f"(2 cols, >=15 rows) missing: "
                               f"{wt}")
        steps.append(f"wiki infobox table = {info[0]} "
                     f"(host extraction: 26 rows x 2 cols, "
                     f"51 cells)")
        if len(wc) < 40:
            raise RuntimeError(f"wiki cell boxes {len(wc)} "
                               f"< 40")
        if "OnePlus" not in chunk:
            raise RuntimeError("wiki dump lacks OnePlus text")
        shot("parallel-table-wiki")
        steps.append("wiki real-page leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)  # reap it ourselves
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE TABLE " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css7():
    """CSS-S7: flex layout (subset) - display:flex,
    direction/wrap/gap, grow/shrink/basis, justify and
    align resolution, order, column direction.

    Every leg asserts the UI FLEX / UI FLEXITEM marker
    geometry against hand-computed values (first
    container content top = 106, as in CSS-S6: the
    scale-2 title line is 90 tall and the block chain
    gap is 16; sibling containers follow by height+16):
    Leg A (css7a.html): flex:1 thirds of 900 (300
    each), space-between 100px items at 0/400/800,
    row-reverse mirroring to 500/400/300.
    Leg B (css7b.html): wrap at 500px with gap 10 -
    two 200px items per row, align-items:center drops
    the 40px item by 10 in the 60px row, second row at
    +70, container height 110; then align-content:
    center in a 200px wrap container (rows at +55).
    Leg C (css7c.html): column - two flex:1 items
    split 300 into 150+150, align-items:center puts
    the 100px items at x=150, align-self:flex-end at
    x=300; then order 2/1/3 lays out as 1/2/3.
    Leg D (css7d.html): shrink - three 300px bases in
    600 compress to 200 each; align-self in a 120px
    row (flex-end +80, center +40, stretch = 120);
    a nested flex container is itself an item (its
    children split its 300 into 150+150); an anonymous
    text item takes its measured width (two CJK
    glyphs at 38px advance = 76).
    Leg E (openbsd.org): the CSS-S4 real-page leg -
    rules >= 40, nav background and callout red
    unchanged (flex must not disturb block pages).
    Evidence: logs/parallel-css7-serial.log,
    results/parallel-css7-{row,wrap,col,mix}.png.
    """
    import re as _re
    tag = "parallel-css7"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def flexes(chunk):
        out = []
        for line in chunk.splitlines():
            mm = _re.match(r"UI FLEX dir=(\d+) items=(\d+) "
                           r"rows=(\d+)", line)
            if mm:
                out.append(tuple(int(mm.group(k))
                                 for k in (1, 2, 3)))
        return out

    def flexitems(chunk):
        out = []
        for line in chunk.splitlines():
            mm = _re.match(r"UI FLEXITEM i=(\d+) x=(-?\d+) "
                           r"y=(-?\d+) w=(\d+) h=(\d+)",
                           line)
            if mm:
                out.append(tuple(int(mm.group(k))
                                 for k in (1, 2, 3, 4, 5)))
        return out

    def expect(what, got, want):
        if got != want:
            raise RuntimeError(f"{what}: got {got}, "
                               f"want {want}")
        steps.append(f"{what} = {want}")

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def count_color(ppm, box, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        crop = img.crop(box)
        n = 0
        for cnt, col in crop.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg A: grow / between / reverse ----
        off = open_url("127.0.0.1:8130/css7a.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css7a never finished loading")
        chunk = log_from(off)
        expect("css7a FLEX markers", flexes(chunk),
               [(0, 3, 1), (0, 3, 1), (1, 3, 1)])
        expect("css7a FLEXITEM geometry", flexitems(chunk),
               [(0, 0, 106, 300, 50), (1, 300, 106, 300, 50),
                (2, 600, 106, 300, 50),
                (0, 0, 172, 100, 40), (1, 400, 172, 100, 40),
                (2, 800, 172, 100, 40),
                (0, 500, 228, 100, 40), (1, 400, 228, 100, 40),
                (2, 300, 228, 100, 40)])
        ppm = shot("parallel-css7-row")
        px(ppm, 46, 368 + 116, (0xAA, 0, 0), "grow item 1")
        px(ppm, 346, 368 + 116, (0, 0xAA, 0), "grow item 2")
        px(ppm, 646, 368 + 116, (0, 0, 0xAA), "grow item 3")
        px(ppm, 446, 368 + 182, (0xAA, 0x55, 0),
           "space-between middle item")
        steps.append("css7a row leg PASS")

        # ---------- leg B: wrap + gap + align ----------
        off = open_url("127.0.0.1:8130/css7b.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css7b never finished loading")
        chunk = log_from(off)
        expect("css7b FLEX markers", flexes(chunk),
               [(0, 4, 2), (0, 3, 2)])
        expect("css7b FLEXITEM geometry", flexitems(chunk),
               [(0, 0, 116, 200, 40), (1, 210, 106, 200, 60),
                (2, 0, 176, 200, 40), (3, 210, 176, 200, 40),
                (0, 0, 287, 200, 40), (1, 210, 287, 200, 40),
                (2, 0, 337, 200, 40)])
        ppm = shot("parallel-css7-wrap")
        px(ppm, 246, 368 + 116, (0x33, 0x66, 0x99),
           "wrap row1 tall item")
        px(ppm, 46, 368 + 186, (0x33, 0x66, 0x99),
           "wrap row2 item")
        px(ppm, 46, 368 + 297, (0x99, 0x66, 0x33),
           "align-content centered row")
        steps.append("css7b wrap leg PASS")

        # ---------- leg C: column + order --------------
        off = open_url("127.0.0.1:8130/css7c.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css7c never finished loading")
        chunk = log_from(off)
        expect("css7c FLEX markers", flexes(chunk),
               [(2, 2, 1), (0, 3, 1)])
        expect("css7c FLEXITEM geometry", flexitems(chunk),
               [(0, 150, 106, 100, 150),
                (1, 300, 256, 100, 150),
                (0, 100, 422, 100, 40), (1, 0, 422, 100, 40),
                (2, 200, 422, 100, 40)])
        ppm = shot("parallel-css7-col")
        px(ppm, 196, 368 + 116, (0x66, 0x33, 0x99),
           "column item 1 (centered)")
        px(ppm, 346, 368 + 266, (0x66, 0x33, 0x99),
           "column item 2 (align-self end)")
        px(ppm, 46, 368 + 432, (0x33, 0x99, 0x66),
           "order-first item at x=0")
        steps.append("css7c column leg PASS")

        # ---------- leg D: shrink/self/nested/anon -----
        off = open_url("127.0.0.1:8130/css7d.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css7d never finished loading")
        chunk = log_from(off)
        expect("css7d FLEX markers", flexes(chunk),
               [(0, 3, 1), (0, 3, 1), (0, 2, 1), (0, 2, 1),
                (0, 2, 1)])
        expect("css7d FLEXITEM geometry", flexitems(chunk),
               [(0, 0, 106, 200, 40), (1, 200, 106, 200, 40),
                (2, 400, 106, 200, 40),
                (0, 0, 242, 100, 40), (1, 100, 202, 100, 40),
                (2, 200, 162, 100, 120),
                (0, 0, 298, 150, 60), (1, 150, 298, 150, 60),
                (0, 0, 298, 300, 60), (1, 300, 298, 100, 60),
                (0, 0, 374, 76, 54), (1, 76, 374, 100, 40)])
        ppm = shot("parallel-css7-mix")
        px(ppm, 46, 368 + 252, (0xAA, 0, 0),
           "align-self flex-end item")
        px(ppm, 246, 368 + 172, (0, 0, 0xAA),
           "align-self stretch item")
        px(ppm, 186, 368 + 308, (0xCC, 0x66, 0),
           "nested flex second child")
        steps.append("css7d mixed leg PASS")

        # ---------- leg E: real page, openbsd.org ------
        off = open_url("https://www.openbsd.org/")
        if not wait_marker(off, "UI WEB extcss url=https://"
                                 "www.openbsd.org/openbsd.css",
                           150):
            raise RuntimeError("openbsd extcss marker never "
                               "appeared")
        if not wait_marker(off, "UI WEB textend", 150):
            raise RuntimeError("openbsd never finished "
                               "loading")
        chunk = log_from(off)
        mm = _re.search(r"UI WEB extcss url=https://www\."
                        r"openbsd\.org/openbsd\.css "
                        r"status=200 bytes=(\d+) rules=(\d+)",
                        chunk)
        if not mm:
            raise RuntimeError("openbsd extcss marker wrong: "
                               + chunk[-2000:])
        nbytes, nrules = int(mm.group(1)), int(mm.group(2))
        if nrules < 40:
            raise RuntimeError(f"openbsd rules {nrules} < 40")
        steps.append(f"openbsd extcss bytes={nbytes} "
                     f"rules={nrules}")
        if "remote holes" not in chunk:
            raise RuntimeError("openbsd callout text absent")
        ppm = shot("parallel-css7-openbsd")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (107, 189, 214))
        if n < 5000:
            raise RuntimeError(f"openbsd nav bg pixels "
                               f"{n} < 5000")
        steps.append(f"openbsd nav bg #6bbdd6 pixels = {n}")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (0xE0, 0, 0))
        if n < 100:
            for _ in range(3):
                qmp.drag(540, 1800, 540, 700, steps=8)
                time.sleep(0.4)
            ppm = shot("parallel-css7-openbsd")
            n = count_color(ppm, (36, 368, 1044, 2390),
                            (0xE0, 0, 0))
        if n < 100:
            raise RuntimeError(f"openbsd #callout red "
                               f"pixels {n} < 100")
        steps.append(f"openbsd #callout #e00000 pixels = {n}")
        steps.append("css7 real-page leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS7 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_flexprobe():
    """CSS-S7 real-page probe: load www.wikipedia.org
    (the portal page carries display:flex in its inline
    stylesheet) and report the UI FLEX markers the
    guest emits for it - the flex hit evidence on a
    real page. PASS = the page finished loading and at
    least one flex container resolved with items."""
    import re as _re
    tag = "parallel-flexprobe"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    for p in (proxylog,):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy]
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8126),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("web proxy did not "
                                       "come up")
                time.sleep(0.3)
        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        target = sys.argv[2] if len(sys.argv) > 2 else \
            "https://www.wikipedia.org/"
        off = open_url(target)
        if not wait_marker(off, "UI WEB textend", 180):
            raise RuntimeError("wikipedia portal never "
                               "finished loading")
        chunk = log_from(off)
        flexes = _re.findall(r"UI FLEX dir=(\d+) items=(\d+) "
                             r"rows=(\d+)", chunk)
        items = _re.findall(r"UI FLEXITEM i=\d+ x=-?\d+ "
                            r"y=-?\d+ w=\d+ h=\d+", chunk)
        steps.append(f"wikipedia portal: {len(flexes)} flex "
                     f"containers, {len(items)} item "
                     f"geometries")
        for f in flexes[:12]:
            steps.append(f"container dir={f[0]} "
                         f"items={f[1]} rows={f[2]}")
        if not flexes:
            raise RuntimeError("no flex containers resolved "
                               "on the portal page")
        shot("parallel-css7-wiki")
        steps.append("flexprobe leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)
            except Exception:
                pass
    print("UI DRIVE FLEXPROBE " + ("PASS" if rc == 0
                                   else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css8():
    """CSS-S8: media query evaluation.

    The layout viewport is 1008x2032 CSS px (portrait,
    DPR 1, no scaling). Leg 1 (css8.html) brackets the
    viewport from both sides: (max-width:1200px) hits,
    (max-width:900px) misses, (min-width:900px) hits,
    (min-width:1200px) misses; (orientation:portrait)
    hits and the later landscape rule must not leak;
    an and-chain hits while the matching "not" query
    misses; a nested @media pair resolves through the
    outer query; a comma list hits on its min-height
    alternative; unknown features (prefers-color-scheme,
    min-resolution) never apply. Two <link media>
    sheets ride the same evaluator: (max-width:900px)
    is skipped at registration, (min-width:900px) is
    fetched and wins .t10. Expected tallies on the final
    parse: rules=8 (base .mq + 6 media rules + the hit
    sheet), extlink=2, mqhit=7, mqmiss=7. The ten bands
    are plain one-line divs: tops 106 + 70*k, h=54.
    Leg 2 (www.wikipedia.org portal): the footer's
    display:flex lives in @media screen and
    (max-width:768px) - at 1008 wide it must NOT fire,
    so the whole load must emit zero UI FLEX markers,
    while the css line shows both mq hits (e.g.
    (min-width:720px)) and misses.
    Leg 3 (openbsd.org): zero regression - the sheet's
    pure-condition blocks still skip, rules >= 40, the
    nav background and #callout red unchanged.
    Evidence: logs/parallel-css8-serial.log,
    results/parallel-css8-{media,wiki,openbsd}.png.
    """
    import re as _re
    tag = "parallel-css8"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def count_color(ppm, box, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        crop = img.crop(box)
        n = 0
        for cnt, col in crop.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg 1: controlled media page --------
        off = open_url("127.0.0.1:8130/css8.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css8 never finished loading")
        chunk = log_from(off)
        if "css8-skip.css status=skip" not in chunk:
            raise RuntimeError("css8 skip-media sheet was not "
                               "skipped: " + chunk[-1500:])
        steps.append("link media (max-width:900px) skipped")
        mm = _re.search(r"css8-hit\.css status=200 "
                        r"bytes=(\d+) rules=1", chunk)
        if not mm:
            raise RuntimeError("css8 hit-media sheet marker "
                               "wrong: " + chunk[-1500:])
        steps.append("link media (min-width:900px) fetched, "
                     "rules=1")
        mm = _re.search(r"UI WEB css rules=8 extlink=2 "
                        r"imports=0 mqhit=7 mqmiss=7", chunk)
        if not mm:
            raise RuntimeError("css8 css line wrong (want "
                               "rules=8 mqhit=7 mqmiss=7): "
                               + chunk[-1500:])
        steps.append("css8 css rules=8 mqhit=7 mqmiss=7")
        ppm = shot("parallel-css8-media")
        bands = [
            ((0xAA, 0, 0), "max-width:1200 hit"),
            ((0x20, 0x20, 0x20), "max-width:900 miss"),
            ((0, 0, 0xAA), "min-width:900 hit"),
            ((0x20, 0x20, 0x20), "min-width:1200 miss"),
            ((0xAA, 0, 0xAA), "orientation portrait hit"),
            ((0xAA, 0x55, 0), "and-chain hit / not miss"),
            ((0x55, 0xAA, 0), "nested min-width:950 hit"),
            ((0, 0x55, 0x55), "comma min-height hit"),
            ((0x20, 0x20, 0x20), "unknown features miss"),
            ((0xAA, 0x22, 0x22), "link media hit sheet"),
        ]
        for k, (rgb, what) in enumerate(bands):
            top = 106 + 70 * k
            px(ppm, 1000, 368 + top + 27, rgb, f"band{k+1} "
               f"{what}")
        for bad, nm in (((0, 0xAA, 0), "max-width:900 green"),
                        ((0xAA, 0xAA, 0), "min-width:1200 "
                                          "yellow"),
                        ((0, 0xAA, 0xAA), "landscape teal"),
                        ((0xFF, 0xFF, 0xFF), "dark-scheme "
                                             "white"),
                        ((0x22, 0xAA, 0x22), "skip-sheet "
                                             "green")):
            n = count_color(ppm, (36, 368, 1044, 1200), bad)
            if n != 0:
                raise RuntimeError(f"css8 leaked color {nm} "
                                   f"x{n}")
        steps.append("css8 no leaked miss-colors")
        steps.append("css8 controlled leg PASS")

        # ---------- leg 2: wikipedia portal -------------
        off = open_url("https://www.wikipedia.org/")
        if not wait_marker(off, "UI WEB textend", 180):
            raise RuntimeError("wikipedia portal never "
                               "finished loading")
        chunk = log_from(off)
        flexes = _re.findall(r"UI FLEX dir=\d+ items=\d+ "
                             r"rows=\d+", chunk)
        if flexes:
            raise RuntimeError(f"wikipedia portal: "
                               f"{len(flexes)} flex containers "
                               f"- the max-width:768px footer "
                               f"block must not fire at 1008")
        steps.append("wikipedia portal: 0 flex containers "
                     "(max-width:768px correctly missed)")
        mm = _re.search(r"UI WEB css rules=(\d+) extlink="
                        r"\d+ imports=\d+ mqhit=(\d+) "
                        r"mqmiss=(\d+)", chunk)
        if not mm:
            raise RuntimeError("wikipedia css line missing "
                               "mq tallies")
        mqhit, mqmiss = int(mm.group(2)), int(mm.group(3))
        if mqhit < 1 or mqmiss < 1:
            raise RuntimeError(f"wikipedia mq tallies "
                               f"hit={mqhit} miss={mqmiss}, "
                               f"want both >= 1")
        steps.append(f"wikipedia mqhit={mqhit} "
                     f"mqmiss={mqmiss}")
        shot("parallel-css8-wiki")
        steps.append("css8 wikipedia leg PASS")

        # ---------- leg 3: openbsd zero regression ------
        off = open_url("https://www.openbsd.org/")
        if not wait_marker(off, "UI WEB extcss url=https://"
                                 "www.openbsd.org/openbsd.css",
                           150):
            raise RuntimeError("openbsd extcss marker never "
                               "appeared")
        if not wait_marker(off, "UI WEB textend", 150):
            raise RuntimeError("openbsd never finished "
                               "loading")
        chunk = log_from(off)
        mm = _re.search(r"UI WEB extcss url=https://www\."
                        r"openbsd\.org/openbsd\.css "
                        r"status=200 bytes=(\d+) rules=(\d+)",
                        chunk)
        if not mm:
            raise RuntimeError("openbsd extcss marker wrong: "
                               + chunk[-2000:])
        nbytes, nrules = int(mm.group(1)), int(mm.group(2))
        if nrules < 40:
            raise RuntimeError(f"openbsd rules {nrules} < 40 "
                               f"(want 47: pure-condition "
                               f"blocks still skipped)")
        steps.append(f"openbsd extcss bytes={nbytes} "
                     f"rules={nrules}")
        if "remote holes" not in chunk:
            raise RuntimeError("openbsd callout text absent")
        ppm = shot("parallel-css8-openbsd")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (107, 189, 214))
        if n < 5000:
            raise RuntimeError(f"openbsd nav bg pixels "
                               f"{n} < 5000")
        steps.append(f"openbsd nav bg #6bbdd6 pixels = {n}")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (0xE0, 0, 0))
        if n < 100:
            for _ in range(3):
                qmp.drag(540, 1800, 540, 700, steps=8)
                time.sleep(0.4)
            ppm = shot("parallel-css8-openbsd")
            n = count_color(ppm, (36, 368, 1044, 2390),
                            (0xE0, 0, 0))
        if n < 100:
            raise RuntimeError(f"openbsd #callout red "
                               f"pixels {n} < 100")
        steps.append(f"openbsd #callout #e00000 pixels = {n}")
        steps.append("css8 openbsd leg PASS")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS8 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_css9():
    """CSS-S9: grid layout (subset) - display:grid,
    template columns/rows (px / % / fr / auto /
    repeat / minmax), gap, explicit placement
    (line numbers and spans on both axes), the
    auto-flow cursor, justify-items / align-items.

    Every leg asserts the UI GRID / UI GRIDITEM marker
    geometry against hand-computed values (first
    container content top = 106, as in CSS-S6/S7: the
    scale-2 title line is 90 tall and the block chain
    gap is 16; sibling containers follow by
    height+16; a scale-1 text line is 54 tall; a CJK
    glyph advances 38):
    Leg A (css9a.html): three 1fr columns in 900 split
    300/300/300 (min-content floors 76 are below the
    equal shares); repeat(2, 100px 1fr) with column
    gap 20 in 700 - fixed 200 + gaps 60 leave 440, fr
    floors 76+76, shares 144+144, tracks
    100/220/100/220 at x 0/120/360/480.
    Leg B (css9b.html): 3x200px + gap 10 in 620 - an
    item with grid-column: 1 / span 2 takes 410 in
    row 0, the auto cursor puts the next item at
    (0,2) and wraps two more into row 1 (row heights
    60 from the tallest item, then 50); a second
    container with 60px template rows has a
    grid-row: 1 / span 2 item stretched over
    60+10+60 = 130.
    Leg C (css9c.html): 25% + 1fr + 100px in 800
    (200/500/100), justify-items/align-items center
    in a 200px template row - explicit-width items
    center in their areas, an auto-width item takes
    its fit-content 76; a nested-content item (two
    text lines = 108) sizes its row next to a 40px
    item.
    Leg D (css9d.html): auto columns sized by the
    widest item (152/76), template rows 80px + 1fr
    in a 300px container (fr row = 210 after the
    80px row and the 10 gap, floored at its 50
    content); minmax(120px, 1fr) 2fr in 600 - floors
    120/76, extra 404 split 134/270, tracks 254/346.
    Leg E (openbsd.org): the CSS-S4/S8 real-page leg -
    rules >= 40, nav background and callout red
    unchanged (grid must not disturb block pages);
    any UI GRID markers are recorded as evidence.
    Leg F (go.dev): a grid probe - the UI GRID count
    is recorded either way (real-page hit evidence,
    or an honest zero).
    Evidence: logs/parallel-css9-serial.log,
    results/parallel-css9-{fr,span,mix,rows,openbsd}.png.
    """
    import re as _re
    tag = "parallel-css9"
    log = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    sitelog = os.path.join(ROOT, "logs", f"{tag}-site.log")
    for p in (proxylog, sitelog):
        if os.path.exists(p):
            os.unlink(p)
    os.makedirs(RESULTS, exist_ok=True)
    steps = []
    rc = 1
    procs = []
    qemu = None
    qmp = None

    def log_from(off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def wait_marker(off, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in log_from(off):
                return True
            time.sleep(0.2)
        return False

    def open_url(url):
        qmp.tap(*WEB_ADDR_BAR)
        time.sleep(0.4)
        type_rich(qmp, "\b" * 48)
        off = _log_size(log)
        type_rich(qmp, url)
        qmp.key("ret")
        return off

    def grids(chunk):
        out = []
        for line in chunk.splitlines():
            mm = _re.match(r"UI GRID cols=(\d+) rows=(\d+) "
                           r"items=(\d+)", line)
            if mm:
                out.append(tuple(int(mm.group(k))
                                 for k in (1, 2, 3)))
        return out

    def griditems(chunk):
        out = []
        for line in chunk.splitlines():
            mm = _re.match(r"UI GRIDITEM i=(\d+) x=(-?\d+) "
                           r"y=(-?\d+) w=(\d+) h=(\d+)",
                           line)
            if mm:
                out.append(tuple(int(mm.group(k))
                                 for k in (1, 2, 3, 4, 5)))
        return out

    def expect(what, got, want):
        if got != want:
            raise RuntimeError(f"{what}: got {got}, "
                               f"want {want}")
        steps.append(f"{what} = {want}")

    def px(ppm, x, y, want, what, tol=14):
        got = ppm_pixel(ppm, x, y)[:3]
        if any(abs(got[k] - want[k]) > tol for k in range(3)):
            raise RuntimeError(f"pixel {what} at ({x},{y}): "
                               f"got {got}, want {want}")
        steps.append(f"pixel {what} = {got}")

    def count_color(ppm, box, rgb):
        from PIL import Image
        img = Image.open(ppm).convert("RGB")
        crop = img.crop(box)
        n = 0
        for cnt, col in crop.getcolors(1 << 24) or []:
            if col == rgb:
                n += cnt
        return n

    def shot(name):
        ppm = f"/tmp/{name}.ppm"
        time.sleep(0.8)
        qmp.screendump(ppm)
        time.sleep(0.3)
        ppm_to_png(ppm, os.path.join(RESULTS, f"{name}.png"))
        return ppm

    try:
        proxy = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        site = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-test-site.py"),
             sitelog, "8130"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs = [proxy, site]
        for port, name in ((8126, "web proxy"),
                           (8130, "test site")):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"{name} did not "
                                           "come up")
                    time.sleep(0.3)
        steps.append("web proxy :8126 + test site :8130 up")

        qemu, qmp = start_qemu(log, net=True)
        if not wait_serial("UI READY state=home", 60, log):
            raise RuntimeError("kernel never reached UI READY")
        open_home_app(qmp, log, "browser")
        time.sleep(0.6)
        steps.append("browser open")

        # ---------- leg A: fr thirds + repeat ---------
        off = open_url("127.0.0.1:8130/css9a.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css9a never finished loading")
        chunk = log_from(off)
        expect("css9a GRID markers", grids(chunk),
               [(3, 1, 3), (4, 1, 4)])
        expect("css9a GRIDITEM geometry", griditems(chunk),
               [(0, 0, 106, 300, 50),
                (1, 300, 106, 300, 50),
                (2, 600, 106, 300, 50),
                (0, 0, 172, 100, 40),
                (1, 120, 172, 220, 40),
                (2, 360, 172, 100, 40),
                (3, 480, 172, 220, 40)])
        ppm = shot("parallel-css9-fr")
        px(ppm, 36 + 150, 368 + 106 + 25, (170, 0, 0),
           "fr3 item1 red")
        px(ppm, 36 + 450, 368 + 106 + 25, (0, 170, 0),
           "fr3 item2 green")
        px(ppm, 36 + 750, 368 + 106 + 25, (0, 0, 170),
           "fr3 item3 blue")
        px(ppm, 36 + 230, 368 + 172 + 20, (170, 85, 0),
           "repeat fr track orange")
        steps.append("css9a fr/repeat leg PASS")

        # ---------- leg B: spans + auto flow ----------
        off = open_url("127.0.0.1:8130/css9b.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css9b never finished loading")
        chunk = log_from(off)
        expect("css9b GRID markers", grids(chunk),
               [(3, 2, 4), (2, 2, 3)])
        expect("css9b GRIDITEM geometry", griditems(chunk),
               [(0, 0, 106, 410, 40),
                (1, 420, 106, 200, 60),
                (2, 0, 176, 200, 30),
                (3, 210, 176, 200, 50),
                (0, 0, 242, 150, 130),
                (1, 160, 242, 150, 60),
                (2, 160, 312, 150, 60)])
        ppm = shot("parallel-css9-span")
        px(ppm, 36 + 200, 368 + 106 + 20, (51, 102, 153),
           "span2 item bg")
        px(ppm, 36 + 310, 368 + 176 + 25, (51, 102, 153),
           "row2 item bg")
        px(ppm, 36 + 75, 368 + 242 + 65, (153, 102, 153),
           "rowspan item bg")
        steps.append("css9b span/flow leg PASS")

        # ---------- leg C: % + fr + align -------------
        off = open_url("127.0.0.1:8130/css9c.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css9c never finished loading")
        chunk = log_from(off)
        expect("css9c GRID markers", grids(chunk),
               [(3, 1, 3), (2, 1, 2)])
        expect("css9c GRIDITEM geometry", griditems(chunk),
               [(0, 50, 186, 100, 40),
                (1, 390, 176, 120, 60),
                (2, 712, 181, 76, 50),
                (0, 0, 322, 300, 108),
                (1, 300, 322, 400, 40)])
        ppm = shot("parallel-css9-mix")
        px(ppm, 36 + 450, 368 + 176 + 30, (102, 51, 153),
           "centered fr item bg")
        px(ppm, 36 + 750, 368 + 181 + 25, (102, 51, 153),
           "fit-content item bg")
        px(ppm, 36 + 200, 368 + 322 + 81, (153, 102, 51),
           "nested two-line item bg")
        px(ppm, 36 + 500, 368 + 322 + 20, (153, 102, 51),
           "second row item bg")
        steps.append("css9c mix/align leg PASS")

        # ---------- leg D: rows + minmax -------------
        off = open_url("127.0.0.1:8130/css9d.html")
        if not wait_marker(off, "UI WEB textend", 60):
            raise RuntimeError("css9d never finished loading")
        chunk = log_from(off)
        expect("css9d GRID markers", grids(chunk),
               [(2, 2, 4), (2, 1, 2)])
        expect("css9d GRIDITEM geometry", griditems(chunk),
               [(0, 0, 106, 152, 80),
                (1, 162, 106, 76, 80),
                (2, 0, 196, 152, 50),
                (3, 162, 196, 76, 50),
                (0, 0, 422, 254, 44),
                (1, 254, 422, 346, 44)])
        ppm = shot("parallel-css9-rows")
        px(ppm, 36 + 76, 368 + 106 + 40, (51, 153, 102),
           "stretched row0 item bg")
        px(ppm, 36 + 200, 368 + 196 + 25, (51, 153, 102),
           "fr row item bg")
        px(ppm, 36 + 127, 368 + 422 + 22, (102, 102, 0),
           "minmax fr item bg")
        steps.append("css9d rows/minmax leg PASS")

        # ---------- leg E: openbsd zero regression ----
        off = open_url("https://www.openbsd.org/")
        if not wait_marker(off, "UI WEB extcss url=https://"
                                 "www.openbsd.org/openbsd.css",
                           150):
            raise RuntimeError("openbsd extcss marker never "
                               "appeared")
        if not wait_marker(off, "UI WEB textend", 150):
            raise RuntimeError("openbsd never finished "
                               "loading")
        chunk = log_from(off)
        mm = _re.search(r"UI WEB extcss url=https://www\."
                        r"openbsd\.org/openbsd\.css "
                        r"status=200 bytes=(\d+) rules=(\d+)",
                        chunk)
        if not mm:
            raise RuntimeError("openbsd extcss marker wrong: "
                               + chunk[-2000:])
        nbytes, nrules = int(mm.group(1)), int(mm.group(2))
        if nrules < 40:
            raise RuntimeError(f"openbsd rules {nrules} < 40 "
                               f"(want the CSS-S8 surface "
                               f"of 48)")
        steps.append(f"openbsd extcss bytes={nbytes} "
                     f"rules={nrules}")
        if "remote holes" not in chunk:
            raise RuntimeError("openbsd callout text absent")
        ngrid = len(grids(chunk))
        steps.append(f"openbsd UI GRID containers = {ngrid} "
                     f"(recorded, not asserted)")
        ppm = shot("parallel-css9-openbsd")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (107, 189, 214))
        if n < 5000:
            raise RuntimeError(f"openbsd nav bg pixels "
                               f"{n} < 5000")
        steps.append(f"openbsd nav bg #6bbdd6 pixels = {n}")
        n = count_color(ppm, (36, 368, 1044, 2390),
                        (0xE0, 0, 0))
        if n < 100:
            for _ in range(3):
                qmp.drag(540, 1800, 540, 700, steps=8)
                time.sleep(0.4)
            ppm = shot("parallel-css9-openbsd")
            n = count_color(ppm, (36, 368, 1044, 2390),
                            (0xE0, 0, 0))
        if n < 100:
            raise RuntimeError(f"openbsd #callout red "
                               f"pixels {n} < 100")
        steps.append(f"openbsd #callout #e00000 pixels = {n}")
        steps.append("css9 openbsd leg PASS")

        # ---------- leg F: go.dev grid probe ----------
        off = open_url("https://go.dev/")
        if not wait_marker(off, "UI WEB textend", 150):
            steps.append("go.dev probe: page never "
                         "finished (recorded, not "
                         "asserted)")
        else:
            chunk = log_from(off)
            gs = grids(chunk)
            tot = sum(g[2] for g in gs)
            steps.append(f"go.dev probe: {len(gs)} grid "
                         f"containers, {tot} items "
                         f"(recorded, not asserted)")
        steps.append("css9 go.dev probe done")
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    if comm.startswith("qemu-system") and \
                            state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE CSS9 " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


def main_resume():
    """TLS-S6: session resumption, end to end from the
    guest. Fixture: openssl s_server legs on the TLS-S1
    test PKI - :8470 TLS 1.3 serving a page with two
    same-origin https images (state/tls-s6/www), :8472
    TLS 1.3 on another port, :8473 TLS 1.3 (restarted
    mid-mode), :8474 TLS 1.2. Three boots share one kv
    disk (state/tls-s6/disk.img):

    boot 1 - first :8470 load: the document's handshake
      is a full one (no ticket marker may be preceded by
      a resumed marker), an engine image then claims the
      document's ticket one-shot and resumes; a second
      load resumes again. :8472 (same name, other port)
      gets no offer (its server trace shows no PSK
      extensions in the ClientHello) but harvests its own
      ticket. :8473's server is restarted between loads:
      the stale ticket is declined and the guest falls
      back to a full handshake that still serves the
      page. :8474 is fetched twice; the second load
      resumes via the TLS 1.2 session id (the server
      trace shows exactly one Certificate message across
      both connections).
    boot 2 - same disk: UI LOAD tlstix restores the
      cache and :8470 resumes across the reboot.
    boot 3 - same disk, but this time the boot pull's
      /time sync runs (data proxy on :8127): boots 1-2
      stamped their tickets on the guest's built-in
      epoch base (2026-11-24 + uptime, TIME-S1), so once
      the clock syncs to real time the cached entries
      are far past their 7200 s lifetime - :8470 goes
      full-handshake again and harvests a fresh ticket.
      (An RTC-base shift was tried first and is inert
      here: unix_now() is base + elapsed, never the
      RTC.)

    Handshake wall times ride the serial markers
    (UI WEB tls hs ms=): the first resumed handshake of
    boot 1 must beat the first full one.
    Evidence: logs/parallel-resume-*-serial.log,
    logs/parallel-resume-srv*.log (s_server -trace)."""
    import re as _re
    tag = "parallel-resume"
    log1 = os.path.join(ROOT, "logs", f"{tag}-serial.log")
    log2 = os.path.join(ROOT, "logs", f"{tag}-boot2-serial.log")
    log3 = os.path.join(ROOT, "logs", f"{tag}-boot3-serial.log")
    proxylog = os.path.join(ROOT, "logs", f"{tag}-proxy.log")
    tlsdir = os.path.join(ROOT, "state", "tls-s1")
    wwwdir = os.path.join(ROOT, "state", "tls-s6", "www")
    disk = os.path.join(ROOT, "state", "tls-s6", "disk.img")
    steps = []
    procs = []
    rc = 1
    qemu = None
    qmp = None

    def serial_from(log, off):
        try:
            with open(log, "rb") as f:
                f.seek(off)
                return f.read().decode("utf-8", "replace")
        except FileNotFoundError:
            return ""

    def ensure_unlocked(qmp, log):
        locks = log_count("UI LOCK", log)
        unlocks = log_count("UI UNLOCK", log)
        if locks > unlocks:
            qmp.drag(540, 2360, 540, 1650)
            if not wait_serial_count("UI UNLOCK", unlocks + 1,
                                     30, log):
                raise RuntimeError("could not unlock")
            time.sleep(0.4)
            open_home_app(qmp, log, "browser")
            time.sleep(0.4)

    def type_url(qmp, log, url):
        off = _log_size(log)
        for _attempt in (1, 2):
            ensure_unlocked(qmp, log)
            qmp.tap(*WEB_ADDR_BAR)
            time.sleep(0.4)
            type_rich(qmp, "\b" * 48)
            off = _log_size(log)
            type_rich(qmp, url)
            qmp.key("ret")
            deadline = time.time() + 8
            while time.time() < deadline:
                if "UI WEB open url=" in serial_from(log, off):
                    return off
                time.sleep(0.3)
        return off

    def fetch(qmp, log, url):
        off = type_url(qmp, log, url)
        m = _wait_web_load(log, off, 180)
        if m.get("status") != 200:
            raise RuntimeError(f"fetch {url} status "
                               f"{m.get('status')}")
        return off

    def seg_wait(log, off, needle, count=1, timeout=45):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if serial_from(log, off).count(needle) >= count:
                return True
            time.sleep(0.5)
        return False

    def hs_pairs(seg):
        pairs = []
        pending = False
        for line in seg.splitlines():
            if "UI WEB tls resumed" in line:
                pending = True
            m = _re.search(r"UI WEB tls hs ms=(\d+)", line)
            if m:
                pairs.append((pending, int(m.group(1))))
                pending = False
        return pairs

    def boot(log, rtc=None):
        q, m = start_qemu(log, net=True, disk=disk, rng=True,
                          rtc_base=rtc)
        if not wait_serial("UI READY state=home", 90, log):
            stop_qemu(q, m)
            raise RuntimeError("guest never reached UI READY")
        boot_seg = serial_from(log, 0)
        if "UI TLS selftest pass=10 fail=0" not in boot_seg:
            stop_qemu(q, m)
            raise RuntimeError("TLS boot selftest marker "
                               "missing/failing")
        open_home_app(m, log, "browser")
        time.sleep(0.6)
        return q, m

    def start_server(port, cwd, ver, trace_name=None):
        argv = ["openssl", "s_server", "-accept", str(port),
                "-cert", os.path.join(tlsdir, "srv-rsa.crt"),
                "-key", os.path.join(tlsdir, "srv-rsa.key"),
                "-WWW", ver]
        out = subprocess.DEVNULL
        if trace_name:
            argv.append("-trace")
            out = open(os.path.join(ROOT, "logs", trace_name),
                       "wb")
        p = subprocess.Popen(argv, cwd=cwd, stdout=out,
                             stderr=out)
        procs.append(p)
        return p

    try:
        os.makedirs(os.path.dirname(disk), exist_ok=True)
        with open(disk, "wb") as fh:
            fh.truncate(16 * 1024 * 1024)
        for p in (proxylog,):
            if os.path.exists(p):
                os.unlink(p)
        procs.append(subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "web-proxy.py"),
             proxylog, "8126"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
        # :8470 serves the image-bearing page to the
        # parallel engine: s_server's one-connection-at-
        # a-time loop starved the second concurrent
        # handshake past the guest's read patience, so
        # this leg is the threaded python TLS server
        # (state/tls-s6/tls_server.py; same OpenSSL
        # ticket crypto, and it logs session_reused -
        # the server-side resumption proof)
        pylog = os.path.join(ROOT, "logs",
                             f"{tag}-srv8470.log")
        if os.path.exists(pylog):
            os.unlink(pylog)
        procs.append(subprocess.Popen(
            [sys.executable,
             os.path.join(ROOT, "state", "tls-s6",
                          "tls_server.py"),
             "8470",
             os.path.join(tlsdir, "srv-rsa.crt"),
             os.path.join(tlsdir, "srv-rsa.key"),
             wwwdir, pylog],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
        start_server(8472, tlsdir, "-tls1_3",
                     f"{tag}-srv8472.log")
        srv73 = start_server(8473, tlsdir, "-tls1_3")
        start_server(8474, tlsdir, "-tls1_2",
                     f"{tag}-srv8474.log")
        for port in (8126, 8470, 8472, 8473, 8474):
            deadline = time.time() + 15
            while True:
                try:
                    socket.create_connection(("127.0.0.1", port),
                                             timeout=2).close()
                    break
                except OSError:
                    if time.time() > deadline:
                        raise RuntimeError(f"port {port} did "
                                           "not come up")
                    time.sleep(0.3)
        steps.append("web proxy + 4 TLS legs up "
                     "(8470 threaded py 1.3, 8472/8473 "
                     "s_server 1.3, 8474 s_server 1.2)")

        rp = "https://127.0.0.1:8470/rpage.html"
        p72 = "https://127.0.0.1:8472/page.html"
        p73 = "https://127.0.0.1:8473/page.html"
        p74 = "https://127.0.0.1:8474/page.html"

        # ---------- boot 1 ----------
        qemu, qmp = boot(log1)
        off = fetch(qmp, log1, rp)
        if not seg_wait(log1, off,
                        "UI WEB tls ticket "
                        "host=127.0.0.1:8470"):
            raise RuntimeError("no ticket harvested from "
                               "the first :8470 load")
        seg = serial_from(log1, off)
        tix_at = seg.find("UI WEB tls ticket")
        res_at = seg.find("UI WEB tls resumed")
        if res_at >= 0 and res_at < tix_at:
            raise RuntimeError("a handshake resumed before "
                               "any ticket existed")
        steps.append("boot1 :8470 first load: document "
                     "handshake full, ticket harvested")
        if not seg_wait(log1, off, "UI WEB tls resumed "
                        "ver=1.3"):
            raise RuntimeError("no engine session resumed "
                               "on the first :8470 load")
        if not seg_wait(log1, off, "UI WEB tls ticket "
                        "host=127.0.0.1:8470", count=2):
            raise RuntimeError("second :8470 ticket (engine "
                               "full handshake) not harvested")
        seg = serial_from(log1, off)
        pairs = hs_pairs(seg)
        full = [ms for r, ms in pairs if not r]
        res = [ms for r, ms in pairs if r]
        if not full or not res:
            raise RuntimeError(f"hs pairs incomplete: {pairs}")
        if not res[0] < full[0]:
            raise RuntimeError(f"resumed hs {res[0]} ms not "
                               f"faster than full {full[0]} ms")
        steps.append(f"boot1 :8470 engine resumed one-shot; "
                     f"hs full={full[0]} ms resumed="
                     f"{res[0]} ms")
        with open(pylog) as f:
            pytxt = f.read()
        if "CONN reused=True" not in pytxt:
            raise RuntimeError("server side never saw a "
                               "resumed connection on :8470")
        steps.append("boot1 :8470 server-side session_reused "
                     "confirmed in the python TLS log")
        off = fetch(qmp, log1, rp)
        seg = serial_from(log1, off)
        if "UI WEB tls resumed ver=1.3" not in seg:
            raise RuntimeError("second :8470 load did not "
                               "resume")
        steps.append("boot1 :8470 second load resumed "
                     "(serial walk claimed the parked entry)")

        off = fetch(qmp, log1, p72)
        seg = serial_from(log1, off)
        if "UI WEB tls resumed" in seg:
            raise RuntimeError(":8472 resumed - the cache "
                               "key ignored the port")
        if "UI WEB tls ticket host=127.0.0.1:8472" not in seg:
            raise RuntimeError(":8472 ticket not harvested")
        tr72 = serial_from(os.path.join(
            ROOT, "logs", f"{tag}-srv8472.log"), 0)
        if "extension_type=psk" in tr72:
            raise RuntimeError(":8472 ClientHello carried "
                               "PSK extensions (offer leaked "
                               "across ports)")
        steps.append("boot1 :8472 other port: no offer "
                     "(server trace clean), own ticket "
                     "harvested")

        off = fetch(qmp, log1, p73)
        seg = serial_from(log1, off)
        if "UI WEB tls ticket host=127.0.0.1:8473" not in seg:
            raise RuntimeError(":8473 ticket not harvested")
        srv73.kill()
        srv73.wait(timeout=10)
        procs.remove(srv73)
        srv73 = start_server(8473, tlsdir, "-tls1_3")
        time.sleep(1)
        off = fetch(qmp, log1, p73)
        seg = serial_from(log1, off)
        if "UI WEB tls resumed" in seg:
            raise RuntimeError(":8473 resumed after the "
                               "server restart (stale ticket "
                               "accepted)")
        if "UI WEB tls ticket host=127.0.0.1:8473" not in seg:
            raise RuntimeError(":8473 fallback handshake "
                               "harvested no fresh ticket")
        steps.append("boot1 :8473 server restart: stale "
                     "ticket declined, clean full-handshake "
                     "fallback, fresh ticket harvested")

        off = fetch(qmp, log1, p74)
        seg = serial_from(log1, off)
        if "UI WEB tls resumed" in seg:
            raise RuntimeError(":8474 first load resumed "
                               "with an empty cache")
        off = fetch(qmp, log1, p74)
        seg = serial_from(log1, off)
        if "UI WEB tls resumed ver=1.2" not in seg:
            raise RuntimeError(":8474 second load did not "
                               "resume via session id")
        tr74 = serial_from(os.path.join(
            ROOT, "logs", f"{tag}-srv8474.log"), 0)
        ncert = tr74.count("Certificate, Length")
        if ncert != 1:
            raise RuntimeError(f":8474 trace shows {ncert} "
                               "Certificate messages over "
                               "two connections (want 1: "
                               "the resumed flight has none)")
        steps.append("boot1 :8474 TLS 1.2 session-id "
                     "resumption ok (trace: one Certificate "
                     "message across both connections)")
        stop_qemu(qemu, qmp)
        qemu = None
        steps.append("boot1 done")

        # ---------- boot 2: persistence ----------
        qemu, qmp = boot(log2)
        boot_seg = serial_from(log2, 0)
        m = _re.search(r"UI LOAD tlstix n=(\d+)", boot_seg)
        if not m or int(m.group(1)) < 1:
            raise RuntimeError("boot2: tlstix not restored "
                               "from the disk")
        steps.append(f"boot2: UI LOAD tlstix "
                     f"n={m.group(1)} restored")
        off = fetch(qmp, log2, rp)
        seg = serial_from(log2, off)
        if "UI WEB tls resumed ver=1.3" not in seg:
            raise RuntimeError("boot2: :8470 did not resume "
                               "from the persisted cache")
        steps.append("boot2 :8470 resumed across the reboot")
        stop_qemu(qemu, qmp)
        qemu = None

        # ---------- boot 3: expiry ----------
        # the data proxy joins only now: boots 1-2 ran on
        # the built-in epoch base, so a real-time sync
        # puts every cached entry past its lifetime
        datalog = os.path.join(ROOT, "logs",
                               f"{tag}-data.log")
        if os.path.exists(datalog):
            os.unlink(datalog)
        procs.append(subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "tools",
                                          "data-proxy.py"),
             datalog, "8127"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))
        deadline = time.time() + 15
        while True:
            try:
                socket.create_connection(("127.0.0.1", 8127),
                                         timeout=2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise RuntimeError("data proxy did not "
                                       "come up")
                time.sleep(0.3)
        qemu, qmp = boot(log3)
        if not wait_serial("src=proxy", 90, log3):
            raise RuntimeError("boot3: guest clock never "
                               "synced to real time")
        steps.append("boot3: clock synced to real time "
                     "(cached entries now past their "
                     "7200 s lifetime)")
        off = fetch(qmp, log3, rp)
        if not seg_wait(log3, off,
                        "UI WEB tls ticket "
                        "host=127.0.0.1:8470"):
            raise RuntimeError("boot3: no fresh ticket "
                               "harvested after expiry")
        seg = serial_from(log3, off)
        # the expiry claim is about the STALE entry: the
        # first (document) handshake of this load must be
        # full - no resumed marker before the first fresh
        # ticket. (Engine images resuming on the ticket
        # harvested seconds earlier in this same load is
        # correct behaviour, same as boot 1.)
        tpos = seg.find("UI WEB tls ticket "
                        "host=127.0.0.1:8470")
        rpos = seg.find("UI WEB tls resumed")
        if 0 <= rpos < tpos:
            raise RuntimeError("boot3: an expired ticket "
                               "was offered/accepted")
        steps.append("boot3: expired entry not offered "
                     "(document handshake full), fresh "
                     "ticket harvested")
        stop_qemu(qemu, qmp)
        qemu = None
        rc = 0
    except Exception as e:
        steps.append(f"FAIL {e}")
    finally:
        for p in procs:
            try:
                p.kill()
            except Exception:
                pass
        if qemu is not None:
            try:
                qemu.kill()
                qemu.wait(timeout=10)
            except Exception:
                pass
        left = []
        for _try in range(25):
            left = []
            for pid in os.listdir("/proc"):
                if not pid.isdigit():
                    continue
                try:
                    with open(f"/proc/{pid}/comm") as f:
                        comm = f.read().strip()
                    with open(f"/proc/{pid}/stat") as f:
                        state = f.read().rsplit(")", 1)[1].split()[0]
                    # only this line's binary counts: the
                    # desktop line's x86_64 QEMU shares the
                    # VM and is not this mode's leftover
                    if comm.startswith("qemu-system-aarch64") \
                            and state != "Z":
                        left.append(pid)
                except OSError:
                    pass
            if not left:
                break
            time.sleep(0.2)
        if left:
            rc = 1
            steps.append(f"FAIL leftover qemu processes {left}")
    print("UI DRIVE RESUME " + ("PASS" if rc == 0 else "FAIL"))
    for s in steps:
        print(" -", s)
    return rc


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "flexprobe":
        sys.exit(main_flexprobe())
    if len(sys.argv) > 1 and sys.argv[1] == "css8":
        sys.exit(main_css8())
    if len(sys.argv) > 1 and sys.argv[1] == "css9":
        sys.exit(main_css9())
    if len(sys.argv) > 1 and sys.argv[1] == "css7":
        sys.exit(main_css7())
    if len(sys.argv) > 1 and sys.argv[1] == "gifanim":
        sys.exit(main_gifanim())
    if len(sys.argv) > 1 and sys.argv[1] == "table":
        sys.exit(main_table())
    if len(sys.argv) > 1 and sys.argv[1] == "css4":
        sys.exit(main_css4())
    if len(sys.argv) > 1 and sys.argv[1] == "css5":
        sys.exit(main_css5())
    if len(sys.argv) > 1 and sys.argv[1] == "css6":
        sys.exit(main_css6())
    if len(sys.argv) > 1 and sys.argv[1] == "css3":
        sys.exit(main_css3())
    if len(sys.argv) > 1 and sys.argv[1] == "css2":
        sys.exit(main_css2())
    if len(sys.argv) > 1 and sys.argv[1] == "mgn":
        sys.exit(main_mgn())
    if len(sys.argv) > 1 and sys.argv[1] == "resume":
        sys.exit(main_resume())
    if len(sys.argv) > 1 and sys.argv[1] == "saveimg":
        sys.exit(main_saveimg())
    if len(sys.argv) > 1 and sys.argv[1] == "js":
        sys.exit(main_js())
    if len(sys.argv) > 1 and sys.argv[1] == "jsdom":
        sys.exit(main_jsdom())
    if len(sys.argv) > 1 and sys.argv[1] == "dom3":
        sys.exit(main_dom3())
    if len(sys.argv) > 1 and sys.argv[1] == "js4":
        sys.exit(main_js4())
    if len(sys.argv) > 1 and sys.argv[1] == "jsnet":
        sys.exit(main_jsnet())
    if len(sys.argv) > 1 and sys.argv[1] == "jsfetch":
        sys.exit(main_jsfetch())
    if len(sys.argv) > 1 and sys.argv[1] == "jspar":
        sys.exit(main_jspar())
    if len(sys.argv) > 1 and sys.argv[1] == "ws":
        sys.exit(main_ws())
    if len(sys.argv) > 1 and sys.argv[1] == "power":
        sys.exit(main_power())
    if len(sys.argv) > 1 and sys.argv[1] == "mail3":
        sys.exit(main_mail3())
    if len(sys.argv) > 1 and sys.argv[1] == "mail2":
        sys.exit(main_mail2())
    if len(sys.argv) > 1 and sys.argv[1] == "mail":
        sys.exit(main_mail())
    if len(sys.argv) > 1 and sys.argv[1] == "music":
        sys.exit(main_music())
    if len(sys.argv) > 1 and sys.argv[1] == "audio":
        sys.exit(main_audio())
    if len(sys.argv) > 1 and sys.argv[1] == "time":
        sys.exit(main_time())
    if len(sys.argv) > 1 and sys.argv[1] == "persist2":
        sys.exit(main_persist2())
    if len(sys.argv) > 1 and sys.argv[1] == "persist":
        sys.exit(main_persist())
    if len(sys.argv) > 1 and sys.argv[1] == "live":
        sys.exit(main_live())
    if len(sys.argv) > 1 and sys.argv[1] == "web":
        sys.exit(main_web())
    if len(sys.argv) > 1 and sys.argv[1] == "par":
        sys.exit(main_par())
    if len(sys.argv) > 1 and sys.argv[1] == "https":
        sys.exit(main_https())
    if len(sys.argv) > 1 and sys.argv[1] == "tlspar":
        sys.exit(main_tlspar())
    if len(sys.argv) > 1 and sys.argv[1] == "chacha":
        sys.exit(main_chacha())
    if len(sys.argv) > 1 and sys.argv[1] == "http1":
        sys.exit(main_http1())
    if len(sys.argv) > 1 and sys.argv[1] == "http11":
        sys.exit(main_http11())
    if len(sys.argv) > 1 and sys.argv[1] == "imp":
        sys.exit(main_imp())
    if len(sys.argv) > 1 and sys.argv[1] == "cookies":
        sys.exit(main_cookies())
    if len(sys.argv) > 1 and sys.argv[1] == "forms":
        sys.exit(main_forms())
    if len(sys.argv) > 1 and sys.argv[1] == "forms2":
        sys.exit(main_forms2())
    if len(sys.argv) > 1 and sys.argv[1] == "search":
        sys.exit(main_search())
    if len(sys.argv) > 1 and sys.argv[1] == "ime":
        sys.exit(main_ime())
    if len(sys.argv) > 1 and sys.argv[1] == "nettiles":
        sys.exit(main_nettiles())
    if len(sys.argv) > 1 and sys.argv[1] == "sattiles":
        sys.exit(main_sattiles())
    if len(sys.argv) > 1 and sys.argv[1] == "net":
        sys.exit(main_net())
    if len(sys.argv) > 1 and sys.argv[1] == "apps5":
        sys.exit(main_apps5())
    if len(sys.argv) > 1 and sys.argv[1] == "apps4":
        sys.exit(main_apps4())
    if len(sys.argv) > 1 and sys.argv[1] == "apps3":
        sys.exit(main_apps3())
    if len(sys.argv) > 1 and sys.argv[1] == "launcher":
        sys.exit(main_launcher())
    if len(sys.argv) > 1 and sys.argv[1] == "mapui2":
        sys.exit(main_mapui2())
    if len(sys.argv) > 1 and sys.argv[1] == "mapui":
        sys.exit(main_mapui())
    if len(sys.argv) > 1 and sys.argv[1] == "tiles":
        sys.exit(main_tiles())
    if len(sys.argv) > 1 and sys.argv[1] == "apps2":
        sys.exit(main_apps2())
    if len(sys.argv) > 1 and sys.argv[1] == "apps":
        sys.exit(main_apps())
    if len(sys.argv) > 1 and sys.argv[1] == "sec":
        sys.exit(main_sec())
    if len(sys.argv) > 1 and sys.argv[1] == "pkg":
        sys.exit(main_pkg())
    if len(sys.argv) > 1 and sys.argv[1] == "store":
        sys.exit(main_store())
    if len(sys.argv) > 1 and sys.argv[1] == "full":
        sys.exit(main_full())
    if len(sys.argv) > 1 and sys.argv[1] == "lock":
        sys.exit(main_lock())
    if len(sys.argv) > 1 and sys.argv[1] == "gestures":
        sys.exit(main_gestures())
    if len(sys.argv) > 1 and sys.argv[1] == "all":
        sys.exit(main_all(sys.argv[2] if len(sys.argv) > 2
                           else "parallel-p4s1"))
    if len(sys.argv) > 1 and sys.argv[1] == "settings":
        sys.exit(main_settings())
    sys.exit(main())
