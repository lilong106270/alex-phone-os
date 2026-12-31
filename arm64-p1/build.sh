#!/bin/sh
# Alex Phone OS P1 build: minimal ARM64 Linux Image.
#   BOARD=virt    (default) QEMU virt, PL011 console, link 0x40080000,
#                 output Image (+ kernel.elf / *.o, as always)
#   BOARD=gauguin SM7225 / Redmi Note 9 Pro 5G: GENI console, timer
#                 INTID 18, link 0x80080000, output Image-gauguin
#                 (+ kernel-g.elf / *-g.o; virt artifacts untouched)
#   DEVLOOP=1     gauguin-only variant: shell returns the device to
#                 fastboot ~5 min after boot (IMEM restart reason +
#                 PSCI SYSTEM_RESET; see board.h). Objects *-gd.o,
#                 output Image-gauguin-devloop; the plain gauguin
#                 artifacts are not touched.
#   RESETTEST=1   gauguin-only variant: plain-reset half of the
#                 auto-loop experiment - ~60 s after the shell comes
#                 up, write the NORMAL restart-reason magic + PSCI
#                 SYSTEM_RESET. Objects *-gr.o, output
#                 Image-gauguin-resettest; mutually exclusive with
#                 DEVLOOP; the plain gauguin artifacts are not touched.
#   HBRESET=1     gauguin-only variant: earliest-C heartbeat (see
#                 kernel.c). Objects *-ghb.o, output
#                 Image-gauguin-hbreset.
#   WDOG=1        gauguin-only variant: MSM hardware watchdog
#                 self-recovery - kernel_main entry arms the SoC
#                 watchdog (bite ~45 s), stage boundaries and the
#                 shell poll pet it. Objects *-gw.o, output
#                 Image-gauguin-wdog.
#   Probe batch (gauguin-adapt/research-boot-audit.md section 8;
#   mutually exclusive with every other variant and each other):
#   PROBE0=1      pure-assembly keystone: IMEM bootloader magic +
#                 watchdog arm + spin (no C). Output
#                 Image-gauguin-probe0 (probe0.S + link-probe.ld).
#   PROBE0B=1     pure-assembly DWC3 soft-connect side channel
#                 (U0 sequence) + NORMAL magic/watchdog return.
#                 Output Image-gauguin-probe0b.
#   PROBE0B2=1    pure-assembly P0B with the order inverted: IMEM
#                 NORMAL magic + watchdog arm FIRST, DWC3 sequence
#                 after, then a bounded pet loop (probe0b2.S).
#                 Output Image-gauguin-probe0b2.
#   PROBE0B3=1    pure-assembly P0B2 + the EL2 purification front
#                 sequence (P2b's PURIFY_EL2 block: SCTLR_EL2 full
#                 write + VBAR_EL2 trip table + ic iallu, gated on
#                 CurrentEL, before any data access) (probe0b3.S).
#                 Output Image-gauguin-probe0b3.
#   PROBE0B4=1    pure-assembly third-channel discriminator
#                 (research-entry-forensics.md section 4): entry
#                 sanitizes BOTH branches (EL2 purification as
#                 P0B3; non-EL2 writes SCTLR_EL1 0x30500800 + tlbi
#                 vmalle1 before any data access), IMEM NORMAL
#                 magic, then paints the continuous-splash
#                 framebuffer (16 MB @ 0xA0000000) green (EL2) or
#                 magenta (non-EL2); watchdog armed only after the
#                 paint as the secondary return path. Header flags
#                 0xA (stock's value). Output
#                 Image-gauguin-probe0b4 (probe0b4.S).
#   PROBE1A=1     pure-assembly 1-bit report: runtime load address
#                 == 0x80080000 ? fastboot : MIUI (via magic).
#                 Output Image-gauguin-probe1a.
#   PROBE1B=1     pure-assembly 1-bit report: entry EL == EL2 ?
#                 fastboot : MIUI. Output Image-gauguin-probe1b.
#   PROBE2=1      HBRESET + purified EL2->EL1 descent in boot.S
#                 (-DPURIFY: stock el2_setup values, SCTLR_EL1
#                 preset, TLB invalidate, SP_EL1 preset). Objects
#                 *-gp2.o, output Image-gauguin-probe2.
#   PROBE2B=1     PROBE2 + the EL2-side front patch (-DPURIFY_EL2:
#                 SCTLR_EL2 full write + VBAR_EL2 trip vectors +
#                 ic iallu at the very front of the PURIFY section,
#                 per research-p2-entry-review.md). Objects
#                 *-gp2b.o, output Image-gauguin-probe2b.
#   PROBE3=1      HBRESET + early VBAR tripwire in boot.S
#                 (-DTRIPWIRE). Objects *-gp3.o, output
#                 Image-gauguin-probe3.
# EXTRA_CFLAGS may carry step-limit defines, e.g. EXTRA_CFLAGS=-DSTOP_AFTER_S3
set -e
cd "$(dirname "$0")"
CC=aarch64-linux-gnu-gcc
LD=aarch64-linux-gnu-ld
OBJCOPY=aarch64-linux-gnu-objcopy
CFLAGS="-ffreestanding -nostdlib -fno-stack-protector -mgeneral-regs-only -O2 -Wall"

BOARD=${BOARD:-virt}
SUF=""
LDSCRIPT=link.ld
OUTIMG=Image
OUTELF=kernel.elf
if [ "$BOARD" = "gauguin" ]; then
  if [ "$BUILD_UI" = "1" ]; then
    echo "BUILD_UI is a virt-only preview; not supported for BOARD=gauguin" >&2
    exit 1
  fi
  EXTRA_CFLAGS="$EXTRA_CFLAGS -DBOARD_GAUGUIN -DSKIP_EL2_PRINT -DUSER_VA=0x40000000 -DKERN_ADDR=0x80080000"
  SUF="-g"
  LDSCRIPT=link-gauguin.ld
  OUTIMG=Image-gauguin
  OUTELF=kernel-g.elf
  if [ "$DEVLOOP" = "1" ] && [ "$RESETTEST" = "1" ]; then
    echo "DEVLOOP and RESETTEST are mutually exclusive variants" >&2
    exit 1
  fi
  if [ "$RESETTEST3" = "1" ] && { [ "$DEVLOOP" = "1" ] || [ "$RESETTEST" = "1" ]; }; then
    echo "RESETTEST3 is mutually exclusive with DEVLOOP/RESETTEST" >&2
    exit 1
  fi
  if [ "$USBPROBE" = "1" ] && { [ "$DEVLOOP" = "1" ] || [ "$RESETTEST" = "1" ] || [ "$RESETTEST3" = "1" ]; }; then
    echo "USBPROBE is mutually exclusive with DEVLOOP/RESETTEST/RESETTEST3" >&2
    exit 1
  fi
  if [ "$HBRESET" = "1" ] && { [ "$DEVLOOP" = "1" ] || [ "$RESETTEST" = "1" ] || [ "$RESETTEST3" = "1" ] || [ "$USBPROBE" = "1" ]; }; then
    echo "HBRESET is mutually exclusive with DEVLOOP/RESETTEST/RESETTEST3/USBPROBE" >&2
    exit 1
  fi
  if [ -n "${HBLADDER:-}" ] && { [ "$DEVLOOP" = "1" ] || [ "$RESETTEST" = "1" ] || [ "$RESETTEST3" = "1" ] || [ "$USBPROBE" = "1" ] || [ "$HBRESET" = "1" ]; }; then
    echo "HBLADDER is mutually exclusive with DEVLOOP/RESETTEST/RESETTEST3/USBPROBE/HBRESET" >&2
    exit 1
  fi
  if [ "$WDOG" = "1" ] && { [ "$DEVLOOP" = "1" ] || [ "$RESETTEST" = "1" ] || [ "$RESETTEST3" = "1" ] || [ "$USBPROBE" = "1" ] || [ "$HBRESET" = "1" ] || [ -n "${HBLADDER:-}" ]; }; then
    echo "WDOG is mutually exclusive with DEVLOOP/RESETTEST/RESETTEST3/USBPROBE/HBRESET/HBLADDER" >&2
    exit 1
  fi
  PROBE_SEL=""
  for v in PROBE0 PROBE0B PROBE0B2 PROBE0B3 PROBE0B4 PROBE1A PROBE1B PROBE2 PROBE2B PROBE3; do
    eval val=\${$v:-}
    if [ "$val" = "1" ]; then
      if [ -n "$PROBE_SEL" ]; then
        echo "probe variants are mutually exclusive with each other" >&2
        exit 1
      fi
      PROBE_SEL=$v
    fi
  done
  if [ -n "$PROBE_SEL" ] && { [ "$DEVLOOP" = "1" ] || [ "$RESETTEST" = "1" ] || [ "$RESETTEST3" = "1" ] || [ "$USBPROBE" = "1" ] || [ "$HBRESET" = "1" ] || [ -n "${HBLADDER:-}" ] || [ "$WDOG" = "1" ]; }; then
    echo "probe variants are mutually exclusive with DEVLOOP/RESETTEST/RESETTEST3/USBPROBE/HBRESET/HBLADDER/WDOG" >&2
    exit 1
  fi
  if [ "$DEVLOOP" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DDEVLOOP"
    SUF="-gd"
    OUTIMG=Image-gauguin-devloop
    OUTELF=kernel-gd.elf
  fi
  if [ "$RESETTEST" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DRESETTEST"
    SUF="-gr"
    OUTIMG=Image-gauguin-resettest
    OUTELF=kernel-gr.elf
  fi
  if [ "$RESETTEST3" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DRESETTEST3"
    SUF="-gr3"
    OUTIMG=Image-gauguin-resettest3
    OUTELF=kernel-gr3.elf
  fi
  if [ "$USBPROBE" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DUSBPROBE"
    SUF="-gu"
    OUTIMG=Image-gauguin-usbprobe
    OUTELF=kernel-gu.elf
  fi
  if [ "$HBRESET" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DHBRESET"
    SUF="-ghb"
    OUTIMG=Image-gauguin-hbreset
    OUTELF=kernel-ghb.elf
  fi
  if [ -n "${HBLADDER:-}" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DHBLADDER=$HBLADDER"
    SUF="-ghl$HBLADDER"
    OUTIMG=Image-gauguin-hbl$HBLADDER
    OUTELF=kernel-ghl$HBLADDER.elf
  fi
  if [ "$WDOG" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DWDOG"
    SUF="-gw"
    OUTIMG=Image-gauguin-wdog
    OUTELF=kernel-gw.elf
  fi
  if [ "$PROBE2" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DHBRESET -DPURIFY"
    SUF="-gp2"
    OUTIMG=Image-gauguin-probe2
    OUTELF=kernel-gp2.elf
  fi
  if [ "$PROBE2B" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DHBRESET -DPURIFY -DPURIFY_EL2"
    SUF="-gp2b"
    OUTIMG=Image-gauguin-probe2b
    OUTELF=kernel-gp2b.elf
  fi
  if [ "$PROBE3" = "1" ]; then
    EXTRA_CFLAGS="$EXTRA_CFLAGS -DHBRESET -DTRIPWIRE"
    SUF="-gp3"
    OUTIMG=Image-gauguin-probe3
    OUTELF=kernel-gp3.elf
  fi
elif [ "$BOARD" != "virt" ]; then
  echo "unknown BOARD=$BOARD (want virt or gauguin)" >&2
  exit 1
fi

if [ "$DEVLOOP" = "1" ] && [ "$BOARD" != "gauguin" ]; then
  echo "DEVLOOP=1 requires BOARD=gauguin" >&2
  exit 1
fi

if [ "$RESETTEST" = "1" ] && [ "$BOARD" != "gauguin" ]; then
  echo "RESETTEST=1 requires BOARD=gauguin" >&2
  exit 1
fi

if [ "$RESETTEST3" = "1" ] && [ "$BOARD" != "gauguin" ]; then
  echo "RESETTEST3=1 requires BOARD=gauguin" >&2
  exit 1
fi

if [ "$USBPROBE" = "1" ] && [ "$BOARD" != "gauguin" ]; then
  echo "USBPROBE=1 requires BOARD=gauguin" >&2
  exit 1
fi

if [ "$HBRESET" = "1" ] && [ "$BOARD" != "gauguin" ]; then
  echo "HBRESET=1 requires BOARD=gauguin" >&2
  exit 1
fi

if [ -n "${HBLADDER:-}" ] && [ "$BOARD" != "gauguin" ]; then
  echo "HBLADDER requires BOARD=gauguin" >&2
  exit 1
fi

if [ "$WDOG" = "1" ] && [ "$BOARD" != "gauguin" ]; then
  echo "WDOG=1 requires BOARD=gauguin" >&2
  exit 1
fi

if { [ "${PROBE0:-}" = "1" ] || [ "${PROBE0B:-}" = "1" ] || [ "${PROBE0B2:-}" = "1" ] || [ "${PROBE0B3:-}" = "1" ] || [ "${PROBE0B4:-}" = "1" ] || [ "${PROBE1A:-}" = "1" ] || [ "${PROBE1B:-}" = "1" ] || [ "${PROBE2:-}" = "1" ] || [ "${PROBE2B:-}" = "1" ] || [ "${PROBE3:-}" = "1" ]; } && [ "$BOARD" != "gauguin" ]; then
  echo "probe variants require BOARD=gauguin" >&2
  exit 1
fi

# Pure-assembly probes (PROBE0/PROBE0B/PROBE0B2/PROBE0B3/PROBE0B4/
# PROBE1A/PROBE1B): standalone minimal images - one .S file +
# link-probe.ld, no C objects at all.
if [ -n "${PROBE_SEL:-}" ] && [ "$PROBE_SEL" != "PROBE2" ] && [ "$PROBE_SEL" != "PROBE2B" ] && [ "$PROBE_SEL" != "PROBE3" ]; then
  case $PROBE_SEL in
    PROBE0)  SRC=probe0.S ;;
    PROBE0B) SRC=probe0b.S ;;
    PROBE0B2) SRC=probe0b2.S ;;
    PROBE0B3) SRC=probe0b3.S ;;
    PROBE0B4) SRC=probe0b4.S ;;
    PROBE1A) SRC=probe1a.S ;;
    PROBE1B) SRC=probe1b.S ;;
  esac
  POUT=$(echo "$PROBE_SEL" | tr 'A-Z' 'a-z')
  $CC $CFLAGS $EXTRA_CFLAGS -c "$SRC" -o "probe-$POUT.o"
  $LD -T link-probe.ld "probe-$POUT.o" -o "probe-$POUT.elf"
  $OBJCOPY -O binary "probe-$POUT.elf" "Image-gauguin-$POUT"
  echo "built: Image-gauguin-$POUT ($(stat -c%s Image-gauguin-$POUT) bytes) [BOARD=$BOARD]"
  exit 0
fi

OBJS="boot$SUF.o vectors$SUF.o sched$SUF.o user$SUF.o kernel$SUF.o"
if [ "$BUILD_UI" = "1" ]; then
  EXTRA_CFLAGS="$EXTRA_CFLAGS -DUI_PREVIEW"
fi

$CC $CFLAGS $EXTRA_CFLAGS -c boot.S -o boot$SUF.o
$CC $CFLAGS $EXTRA_CFLAGS -c vectors.S -o vectors$SUF.o
$CC $CFLAGS $EXTRA_CFLAGS -c sched.S -o sched$SUF.o
$CC $CFLAGS $EXTRA_CFLAGS -c user.S -o user$SUF.o
$CC $CFLAGS $EXTRA_CFLAGS -c kernel.c -o kernel$SUF.o
if [ "$BUILD_UI" = "1" ]; then
  python3 gen-pkg.py
  # Blobs are in the repo; only repack when the source cache exists
  # (fresh clone without tiles-cache builds from the shipped blob).
  if [ -f ../tiles-cache/manifest.json ]; then
    python3 ../tools/pack-tiles.py
  fi
  if [ ! -f images.bin ]; then
    python3 ../tools/pack-images.py
  fi
  $CC $CFLAGS $EXTRA_CFLAGS -c tiles_blob.S -o tiles_blob.o
  $CC $CFLAGS $EXTRA_CFLAGS -c images_blob.S -o images_blob.o
  $CC $CFLAGS $EXTRA_CFLAGS -c ui.c -o ui.o
  OBJS="$OBJS ui.o tiles_blob.o images_blob.o"
  # JS-S1: the QuickJS cluster (js/: engine + musl libm
  # subset + fake libc headers, vendored from the JS-S0
  # experiment) plus js_shim.c / jsrun.c / js_tramp.S.
  # ONLY this group drops -mgeneral-regs-only (the engine
  # is FP code; the rest of the tree stays general-regs).
  # The default (non-UI) build never sees these objects,
  # so the gate MD5 is unaffected. libgcc supplies the
  # 128-bit division helpers libbf references.
  JSCFLAGS=$(echo "$CFLAGS" | sed 's/-mgeneral-regs-only//')
  JSCFLAGS="$JSCFLAGS -fno-builtin -DCONFIG_VERSION=\"2024-01-13\" -DCONFIG_BIGNUM"
  JSOBJS=""
  for f in quickjs cutils libbf libregexp libunicode; do
    $CC $JSCFLAGS -Ijs/inc -Ijs -c "js/$f.c" -o "js_$f.o"
    JSOBJS="$JSOBJS js_$f.o"
  done
  for f in js/libm/*.c; do
    o="js_libm_$(basename "${f%.c}").o"
    $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c "$f" -o "$o"
    JSOBJS="$JSOBJS $o"
  done
  $CC $JSCFLAGS -Ijs/inc -Ijs -c js_shim.c -o js_shim.o
  $CC $JSCFLAGS -Ijs/inc -Ijs -c jsrun.c -o jsrun.o
  # MEDIA-S1: the float WAV/MP3 decoder joins the JS
  # group (same no-general-regs flags + musl libm);
  # ui.c stays integer-only and calls it via mediadec.h
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c mediadec.c -o mediadec.o
  # OPUS-S1: Opus packet layer + SILK/CELT halves join
  # the same float group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c opusdec.c -o opusdec.o
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c opus_silk.c -o opus_silk.o
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c opus_celt.c -o opus_celt.o
  # VORBIS-S1: Vorbis I decoder joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c vorbisdec.c -o vorbisdec.o
  # FLAC-S1: FLAC decoder joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c flacdec.c -o flacdec.o
  # AAC-S1: AAC-LC decoder joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c aacdec.c -o aacdec.o
  # WEBGL-S1: software WebGL joins the same float group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c webgl.c -o webgl.o
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c wasm.c -o wasm.o
  # SW-S1: service worker + cache storage joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c sw.c -o sw.o
  # RTC-S1: WebRTC data channels join the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c rtc.c -o rtc.o
  # WEBGPU-S1: WebGPU software subset joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c webgpu.c -o webgpu.o
  # H3-S1: QUIC/HTTP3/WebTransport joins the same float group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c h3.c -o h3.o
  # WAUDIO-S1: Web Audio subset joins the same float group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c waudio.c -o waudio.o
  # ANIMAPI-S1: Web Animations + CSS animations subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c anim.c -o anim.o
  # WORKER-S1: Web Workers subset joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c worker.c -o worker.o
  # HOUDINI-S1: CSS Houdini subset joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c houdini.c -o houdini.o
  # CODECS-S1: WebCodecs subset joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c codecs.c -o codecs.o
  # ENCODER-S1: WebCodecs encoder cores, same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c encoder.c -o encoder.o
  # XR-S1: WebXR inline subset joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c xr.c -o xr.o
  # DEVICE-S1: device API subset joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c device.c -o device.o
  # PWA-S1: manifest/install JS surface joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c pwa.c -o pwa.o
  # NOTIF-S1: Notifications JS surface joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c notif.c -o notif.o
  # CLIP-S1: Clipboard + Web Share JS surface joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c clip.c -o clip.o
  # CRED-S1: Credential Management + WebAuthn JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c cred.c -o cred.o
  # PAY-S1: Payment Request JS surface joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c pay.c -o pay.o
  # WEBUSB-S1: WebUSB/WebBluetooth/WebNFC JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c webusb.c -o webusb.o
  # MSESSION-S1: Media Session + Document PiP JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c msession.c -o msession.o
  # SPEECH-S1: Web Speech JS surface joins the same group
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c speech.c -o speech.o
  # MIDI-S1: Web MIDI + Gamepad JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c midi.c -o midi.o
  # SERIAL-S1: Web Serial/WebHID JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c serial.c -o serial.o
  # RECORD-S1: getUserMedia/MediaRecorder JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c record.c -o record.o
  # BGSYNC-S1: Background Sync/Fetch + Badging JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c bgsync.c -o bgsync.o
  # INTL-S1: Intl subset JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c intl.c -o intl.o
  # SENSOR-S1: Generic Sensor API JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c sensor.c -o sensor.o
  # CRYPTO-S1: WebCrypto SubtleCrypto subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c crypto.c -o crypto.o
  # TEMPORAL-S1: Temporal API subset JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c temporal.c -o temporal.o
  # NAV-S1: Navigation API + View Transitions JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c nav.c -o nav.o
  # SHADOW-S1: Shadow DOM + Custom Elements JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c shadow.c -o shadow.o
  # OBSERVER-S1: Intersection/Resize/Mutation Observer
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c observer.c -o observer.o
  # PERF-S1: Performance API subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c perf.c -o perf.o
  # URLPAT-S1: URLPattern + URLSearchParams JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c urlpat.c -o urlpat.o
  # STREAM-S1: Streams API JS surface
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c stream.c -o stream.o
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c a11y.c -o a11y.o
  # INPUT-S1: Pointer/Touch/Mouse/Wheel events
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c input.c -o input.o
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c sel.c -o sel.o
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c iframe.c -o iframe.o
  # CSP-S1: Content Security Policy subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c csp.c -o csp.o
  # TT-S1: Trusted Types + Sanitizer subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c tt.c -o tt.o
  # COOPCOEP-S1: cross-origin isolation subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c coopcoep.c -o coopcoep.o
  # PNA-S1: private network access subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c pna.c -o pna.o
  # PERMPOL-S1: Permissions Policy subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c permpol.c -o permpol.o
  # FETCHMETA-S1: Fetch Metadata + Referrer Policy subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c fetchmeta.c -o fetchmeta.o
  # SRI-S1: Subresource Integrity + Client Hints subset
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c sri.c -o sri.o
  # WGATE-S1: worker/SW realm fetch gate (shared)
  $CC $JSCFLAGS -Ijs/inc -Ijs -Ijs/libm -c wgate.c -o wgate.o
  $CC $CFLAGS $EXTRA_CFLAGS -c js_tramp.S -o js_tramp.o
  LIBGCC=$(aarch64-linux-gnu-gcc -print-libgcc-file-name)
  OBJS="$OBJS $JSOBJS js_shim.o jsrun.o mediadec.o opusdec.o opus_silk.o opus_celt.o vorbisdec.o flacdec.o aacdec.o webgl.o wasm.o sw.o rtc.o webgpu.o h3.o waudio.o anim.o worker.o houdini.o codecs.o encoder.o xr.o device.o pwa.o notif.o clip.o cred.o pay.o webusb.o msession.o speech.o midi.o serial.o record.o bgsync.o intl.o sensor.o crypto.o temporal.o nav.o shadow.o observer.o perf.o urlpat.o stream.o a11y.o input.o sel.o iframe.o csp.o tt.o coopcoep.o pna.o permpol.o fetchmeta.o sri.o wgate.o js_tramp.o $LIBGCC"
fi
$LD -T $LDSCRIPT $OBJS -o $OUTELF
$OBJCOPY -O binary $OUTELF $OUTIMG
echo "built: $OUTIMG ($(stat -c%s $OUTIMG) bytes) [BOARD=$BOARD]"
