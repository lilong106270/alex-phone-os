#!/usr/bin/env python3
# IME-S1: generate the pinyin dictionary for the guest UI
# (arm64-p1/ime_data.h) and, with --apply-font, append the
# high-frequency glyphs the font is missing to gen-font.py.
#
# Data sources (both public, both pinned - the numbers below
# are only reproducible with these exact packages):
#   * readings: pypinyin 0.55.0 (its bundled pinyin data
#     derives from the public pinyin-data / CC-CEDICT sets).
#     One reading per character: pypinyin's default (most
#     common) reading - polyphonic characters keep only that
#     first reading, the same rule the desktop IME states.
#   * frequencies: jieba 0.42.1's bundled dict.txt (public
#     corpus word frequencies). Character frequency is the
#     sum of the frequencies of the words containing the
#     character; the two-character word list is ranked by
#     word frequency directly.
#
# Dictionary scope (stated in CHECKPOINT IME-S1):
#   * single characters: every Han glyph in the font that
#     has a pinyin reading, ordered per syllable by corpus
#     frequency (ties: codepoint order, so output is stable);
#   * glyph append: Han characters in the corpus top-1000
#     by frequency that the font lacks are appended to
#     gen-font.py's CJK_CHARS (in frequency order) so the
#     top-1000 set is covered 100%;
#   * words: the top 600 two-character words by frequency
#     whose characters are both in the (extended) glyph set
#     and whose pinyin is plain [a-z] per character.
#
# Usage:
#   gen-ime-dict.py             -> write arm64-p1/ime_data.h
#   gen-ime-dict.py --apply-font-> first append missing
#                                  top-1000 glyphs to
#                                  gen-font.py, then write
#                                  ime_data.h against the
#                                  extended set
# Requires: pip packages pypinyin and jieba (see versions
# above); run with any python3 that has them importable.
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
GEN_FONT = os.path.join(ROOT, "arm64-p1", "gen-font.py")
OUT = os.path.join(ROOT, "arm64-p1", "ime_data.h")

TOP_CHARS = 1000      # glyph coverage target (corpus rank)
MAX_WORDS = 600       # two-character word cap
MIN_WORD_FREQ = 1     # (ranking decides; kept for clarity)


def glyph_chars():
    src = open(GEN_FONT, encoding="utf-8").read()
    m = re.search(r'CJK_CHARS = "(.*?)"', src, re.S)
    if not m:
        raise RuntimeError("CJK_CHARS not found in gen-font.py")
    return list(dict.fromkeys(m.group(1))), src, m


def is_han(c):
    return "一" <= c <= "鿿"


def load_freq():
    import jieba
    dpath = os.path.join(os.path.dirname(jieba.__file__),
                         "dict.txt")
    charfreq = {}
    wordfreq = {}
    with open(dpath, encoding="utf-8") as f:
        for line in f:
            p = line.split()
            if len(p) < 2:
                continue
            w, fr = p[0], int(p[1])
            wordfreq[w] = fr
            for c in w:
                if is_han(c):
                    charfreq[c] = charfreq.get(c, 0) + fr
    return charfreq, wordfreq


def reading(ch):
    from pypinyin import Style, lazy_pinyin
    py = lazy_pinyin(ch, style=Style.NORMAL)[0]
    return py.replace("ü", "v")


def main():
    apply_font = "--apply-font" in sys.argv
    glyphs, src, m = glyph_chars()
    gset = set(glyphs)
    charfreq, wordfreq = load_freq()
    ranked = sorted(charfreq.items(), key=lambda kv: -kv[1])
    rank_of = {c: i + 1 for i, (c, _f) in enumerate(ranked)}

    append = [c for c, _f in ranked[:TOP_CHARS] if c not in gset]
    if apply_font and append:
        new_src = (src[:m.start(1)] + m.group(1) + "".join(append)
                   + src[m.end(1):])
        with open(GEN_FONT, "w", encoding="utf-8") as f:
            f.write(new_src)
        glyphs = glyphs + append
        gset = set(glyphs)
        print(f"font: appended {len(append)} glyphs to CJK_CHARS")
    elif append:
        print(f"font: {len(append)} top-{TOP_CHARS} glyphs are "
              "missing (run with --apply-font to append); the "
              "dictionary below covers the current set only")

    han = [c for c in glyphs if is_han(c)]
    # --- single characters grouped by syllable -------------
    syl = {}
    noread = []
    for c in han:
        py = reading(c)
        if not re.fullmatch(r"[a-z]+", py or ""):
            noread.append(c)
            continue
        syl.setdefault(py, []).append(c)
    for py in syl:
        syl[py].sort(key=lambda c: (-charfreq.get(c, 0), ord(c)))
    syl_names = sorted(syl.keys())

    # --- two-character words -------------------------------
    words = []
    for w, fr in wordfreq.items():
        if len(w) != 2 or not all(is_han(c) for c in w):
            continue
        if not all(c in gset for c in w):
            continue
        p1, p2 = reading(w[0]), reading(w[1])
        if not (re.fullmatch(r"[a-z]+", p1 or "")
                and re.fullmatch(r"[a-z]+", p2 or "")):
            continue
        words.append((w, p1 + p2, fr))
    words.sort(key=lambda t: (-t[2], t[0]))
    words = words[:MAX_WORDS]

    # --- emit ----------------------------------------------
    lines = []
    lines.append("/* generated by tools/gen-ime-dict.py - "
                 "do not edit")
    lines.append("   readings: pypinyin 0.55.0 (default/first "
                 "reading only);")
    lines.append("   frequencies: jieba 0.42.1 dict.txt "
                 "(public corpus word frequencies).")
    lines.append(f"   scope: {len(han)} Han glyphs, "
                 f"{sum(len(v) for v in syl.values())} with "
                 f"readings, {len(syl_names)} syllables, "
                 f"{len(words)} two-character words. */")
    offs = []
    blob = ""
    for name in syl_names:
        offs.append(len(blob))
        blob += name + "\0"
    lines.append(f"#define IME_SYL_COUNT {len(syl_names)}")
    # a numeric byte array, NOT a string literal: in C a
    # "\x00" escape greedily eats following hex digits
    # ("\x00a" is one byte), which garbled a literal blob
    lines.append("static const char ime_syl_names[] = {")
    raw = blob.encode("utf-8")
    for i in range(0, len(raw), 16):
        lines.append("    " + ",".join(f"0x{v:02x}" for v in
                                       raw[i:i + 16]) + ",")
    lines.append("};")
    lines.append("static const u16 ime_syl_off[] = {")
    for i in range(0, len(offs), 12):
        lines.append("    " + ",".join(str(v) for v in
                                       offs[i:i + 12]) + ",")
    lines.append("};")
    chars = []
    coff = [0]
    for name in syl_names:
        chars.extend(ord(c) for c in syl[name])
        coff.append(len(chars))
    lines.append(f"#define IME_SYL_CHARS {len(chars)}")
    lines.append("static const u32 ime_syl_chars[] = {")
    for i in range(0, len(chars), 8):
        lines.append("    " + ",".join(f"0x{v:x}" for v in
                                       chars[i:i + 8]) + ",")
    lines.append("};")
    lines.append("static const u16 ime_syl_char_off[] = {")
    for i in range(0, len(coff), 12):
        lines.append("    " + ",".join(str(v) for v in
                                       coff[i:i + 12]) + ",")
    lines.append("};")
    lines.append(f"#define IME_WORD_COUNT {len(words)}")
    lines.append("static const struct { const char *py; "
                 "const char *text; } ime_words[] = {")
    for w, py, _fr in words:
        lines.append(f'    {{"{py}", "{w}"}},')
    lines.append("};")
    with open(OUT, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")

    top_cov = sum(1 for c, _f in ranked[:TOP_CHARS] if c in gset)
    print(f"glyphs: {len(glyphs)} total, {len(han)} Han")
    print(f"readings: {sum(len(v) for v in syl.values())} chars "
          f"in {len(syl_names)} syllables; no-reading: "
          f"{len(noread)} {''.join(noread[:20])}")
    print(f"top-{TOP_CHARS} coverage: {top_cov}/{TOP_CHARS}")
    print(f"words: {len(words)} (cutoff freq "
          f"{words[-1][2] if words else 0})")
    print(f"wrote {OUT}")


if __name__ == "__main__":
    main()
