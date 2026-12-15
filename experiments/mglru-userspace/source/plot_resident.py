#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Print an address-free SVG only after both three-minute logs verify."""
import argparse
from pathlib import Path
from xml.sax.saxutils import escape

from check_resident import compare, verify_run

INK, MUTED = "#122c44", "#405970"
HOT, TAG, LOST = "#83d3c2", "#ffcc67", "#a72816"
COLD = "#dfe6ee"


def render(shadow, protect):
    compare(shadow, protect)
    rows = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1152 728" '
            'width="1152" height="728" role="img" aria-labelledby="title desc">',
            '<title id="title">三分鐘的熱區與回收頁</title>',
            '<desc id="desc">每格一頁。左側只記錄主機 PEBS，右側採用命中保護。'
            '每輪回收 32 頁。圓點表示收走的普通頁，叉號表示收走的指定熱頁。</desc>',
            '<defs>']
    add = rows.append
    for name, color in (("hot", HOT), ("tag", TAG), ("cold", COLD)):
        add(f'<pattern id="{name}" width="13" height="13" patternUnits="userSpaceOnUse">'
            f'<rect width="11" height="11" rx="2" fill="{color}"/></pattern>')
    add('</defs><rect width="1152" height="728" rx="14" fill="#fff"/>')
    add('<g font-family="Noto Sans CJK TC, Microsoft JhengHei, sans-serif" fill="#122c44">')

    def label(x, y, text, size=16, weight=400, color=INK, align="start"):
        add(f'<text x="{x}" y="{y}" font-size="{size}" font-weight="{weight}" '
            f'fill="{color}" text-anchor="{align}">{escape(str(text))}</text>')

    def mark(x, y, lost):
        if lost:
            add(f'<path d="M{x-3} {y-3}l6 6m0 -6l-6 6" stroke="{LOST}" '
                'stroke-linecap="round" stroke-width="2.5"/>')
        else:
            add(f'<circle cx="{x}" cy="{y}" r="4" fill="{INK}"/>')

    label(36, 51, "三分鐘的熱區與回收頁", 30, 700)
    label(1116, 48, "每格 1 頁　每列 32 頁　從左到右編號", 17, color=MUTED, align="end")
    for x, color, name, victim in (
            (36, HOT, "原映射熱區", False), (220, TAG, "第二映射指定熱頁", False),
            (477, COLD, "其餘頁面", False), (649, COLD, "實際回收", True),
            (821, TAG, "指定熱頁遭回收", True)):
        add(f'<rect x="{x}" y="80" width="16" height="16" rx="3" fill="{color}"/>')
        if victim:
            mark(x+8, 88, color == TAG)
        label(x+24, 94, name, 17)
    for x, name, result in ((210, "只記錄 PEBS", shadow), (694, "採用 PEBS", protect)):
        label(x, 148, name, 22, 700)
        total = sum(result["hits"])
        label(x+414, 147, f"實收 96 頁，含指定熱頁 {total} 頁", 17, 700,
              LOST if total else "#006358", "end")
    for phase, first in enumerate((0, 128, 0)):
        y = 188 + 174 * phase
        add(f'<path d="M36 {y-21}h1080" stroke="#ccd7e0"/>')
        label(36, y+26, f"{phase*60}–{phase*60+60} 秒", 19, 700)
        label(36, y+58, "原映射熱區", 15, color=MUTED)
        label(36, y+80, f"{128-first}–{255-first}", 18, 700, "#006358")
        label(36, y+115, "指定熱頁", 15, color=MUTED)
        label(36, y+138, f"{first}–{first+7}", 18, 700)
        for x, result in ((210, shadow), (694, protect)):
            # Translate the grid as a unit so the pattern starts at page 0.
            add(f'<g transform="translate({x} {y})">')
            for j in range(8):
                label(-10, 13*j+10, 32*j, 11, color=MUTED, align="end")
            cold_y = 52 if first else 0
            add(f'<rect y="{52-cold_y}" width="416" height="52" fill="url(#hot)"/>')
            add(f'<rect y="{cold_y}" width="416" height="52" fill="url(#cold)"/>')
            add(f'<rect y="{cold_y}" width="104" height="13" fill="url(#tag)"/>')
            hit = []
            mask = result["masks"][phase]
            for page in range(256):
                if mask & (1 << page):
                    tagged = first <= page < first+8
                    if tagged:
                        hit.append(page)
                    add(f'<g><title>實收第 {page} 頁</title>')
                    mark(13*(page % 32)+5.5, 13*(page // 32)+5.5, tagged)
                    add('</g>')
            label(0, 134, "實收 32 頁", 16, color=MUTED)
            status = "收走第 " + "、".join(map(str, hit)) + " 頁" if hit else "指定熱頁全數保留"
            label(414, 134, status, 17, 700, LOST if hit else "#006358", "end")
            add('</g>')
    add('</g></svg>')
    return "\n".join(rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("shadow", type=Path)
    parser.add_argument("protect", type=Path)
    args = parser.parse_args()
    try:
        svg = render(verify_run("minute", args.shadow), verify_run("minute", args.protect))
    except (OSError, ValueError) as exc:
        parser.exit(1, f"FAIL {exc}\n")
    print(svg)
