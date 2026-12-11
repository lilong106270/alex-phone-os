# webp-enc — fixture encoders for WEBP-S1

Two one-off encoder tools used to produce the extra
host-test fixtures in `state/webp-s1/extra/` (Pillow's
encoder alone cannot cover the whole VP8 feature
space):

- `webp_enc.c` — links the system libwebp
  (`/lib/x86_64-linux-gnu/libwebp.so.7`) with the
  libwebp 1.3.2 public headers (`encode.h`, `types.h`,
  vendored here) and encodes raw RGB888 with an explicit
  config: `webp_enc in.rgb w h quality filter_type out
  [partitions_log2 sharpness]` (filter_type 0 = simple,
  1 = strong, libwebp config semantics).
  Build: `gcc -I. -o webp_enc webp_enc.c /lib/x86_64-linux-gnu/libwebp.so.7`
- `vpx_enc.c` — links the system libvpx
  (`/lib/x86_64-linux-gnu/libvpx.so.9`, public headers
  from libvpx v1.14.1 under a `vpx/` include dir) and
  encodes one I420 frame as a VP8 keyframe with
  `VP8E_SET_TOKEN_PARTITIONS`: `vpx_enc in.yuv w h
  token_parts_log2 out.frame`. The caller wraps the
  frame packet into a RIFF/WEBP container (see
  gen-webp-tests.py history / WEBP-S1 checkpoint).

Fixtures produced (in `state/webp-s1/extra/`):
`parts8.webp` (libwebp, 8 partitions requested — the
still encoder still emits 1; kept as evidence),
`simplef.webp` (simple loop filter), `sharp6.webp`
(strong filter, sharpness 6), `vpxparts2/4/8.webp`
(libvpx keyframes with 2/4/8 token partitions wrapped
as WebP).
