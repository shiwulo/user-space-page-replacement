#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Draw the 16 test pages from a verified, raw three-minute TCG recording."""
import argparse
from pathlib import Path
from xml.sax.saxutils import escape

from check_minute import NS, read_verified


def render(windows):
    rows = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1040 648" '
            'width="1040" height="648" role="img" aria-labelledby="title desc">',
            '<title id="title">每分鐘切換熱頁的主機 PEBS 樣本</title>',
            '<desc id="desc">橫向為客體測試頁 0 到 15，縱向為九個取樣窗。'
            '每格是指定位移的命中數，灰格表示零次。</desc>',
            '<rect width="1040" height="648" rx="16" fill="#ffffff"/>',
            '<g font-family="Noto Sans CJK TC, Microsoft JhengHei, sans-serif" '
            'text-anchor="middle">']
    add = rows.append

    def label(x, y, text, size=16, weight=400, color="#163550", align="middle"):
        add(f'<text x="{x}" y="{y}" font-size="{size}" font-weight="{weight}" '
            f'fill="{color}" text-anchor="{align}">{escape(str(text))}</text>')

    label(32, 48, "每分鐘切換熱頁", 28, 700, align="start")
    label(1008, 46, "QEMU TCG　主機 PEBS　客體測試頁命中次數", 17, align="end")
    for x, color, name in ((355, "#08645d", "A 區"), (747, "#305899", "B 區")):
        add(f'<path d="M{x-184} 104h368" stroke="{color}" stroke-width="3"/>')
        label(x, 92, name, 19, 700, color)
    label(64, 130, "客體秒")
    label(132, 130, "熱區")
    label(979, 130, "合計")
    for p in range(16):
        label(187 + 48*p + 8*(p//8), 130, p, 15)
    total = 0
    for i, (elapsed, group, hits) in enumerate(windows):
        y = 146 + i*44 + (i//3)*14
        ink = "#08645d" if group == "A" else "#305899"
        label(64, y+25, f"{elapsed/NS:.2f}")
        label(132, y+25, group, 17, 700, ink)
        add(f'<g id="window-{i+1}">')
        for p, n in enumerate(hits):
            x = 187 + 48*p + 8*(p//8)
            color = ink if n else "#eaf0f5"
            add(f'<rect x="{x-22}" y="{y}" width="44" height="38" rx="5" fill="{color}"/>')
            label(x, y+25, n, 16, 600, "#ffffff" if n else "#52677b")
        add('</g>')
        label(979, y+25, sum(hits), 17, 700)
        total += sum(hits)
    add('<path d="M32 584h976" stroke="#cfdce6"/>')
    label(32, 619, "每格計入頁號與頁內位移均相符的樣本，灰格為零。", 16, align="start")
    label(1008, 619, f"九窗合計 {total} 筆", 18, 700, align="end")
    add('</g></svg>')
    return "\n".join(rows)


def plot(run):
    _, _, windows, _ = read_verified("minute", run, require_raw=True)
    return render(windows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    args = parser.parse_args()
    try:
        print(plot(args.run))
    except (OSError, ValueError) as exc:
        parser.exit(1, f"FAIL {exc}\n")
