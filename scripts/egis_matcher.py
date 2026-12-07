#!/usr/bin/env python3
"""Windows EgisTec 引擎的 Python 复刻（第一阶段：结构忠实、参数近似）。

依据（docs/windows-engine-tables.md + comparison.md §7）：
  1. 平场归一化（背景除法近似：减局部均值）
  2. 梯度张量 → 兴趣点（3×3 极大值 + NMS）
  3. 每点方向（梯度角）+ 11×11 金字塔权重方向直方图描述子 → 二值化
  4. 双向互为唯一海明 NN（双向拒绝最近距离并列、先过滤海明预算）+
     平移簇及方向一致性投票（≥5 票；两侧特征数均须 11..120）

评分刻度仍独立于 C 实现；历史阈值未经新对应策略验证，不能据此推断 FAR/FRR。

用法：
  python3 scripts/egis_matcher.py <gallery_dir> <probe_dir>
"""
import argparse
import math
import pathlib
import sys

# Conservative containment policy, not a claim of Windows-engine identity.
MIN_FEATURES = 11
MAX_FEATURES = 120
MIN_MATCHED = 5
HAMMING_BUDGET = 115        # 512bit 顶档描述子（Windows 原值 115/512）
ANGLE_TOL_DEG = 12
POS_TOL_PX = 8
NBINS = 32                  # 方向 bin 数（11.25°/bin，atan2 LUT 级精度）

W11 = None                  # 11x11 金字塔权重（从 DLL 提取的 11 抽头核外积）

# DLL RVA 0x3ffd0 提取的 11 个对称核（全部正系数，和=32768）= 取向脊线模板
# 取向4 在 DLL 中是 7 抽头（早前提取误补成 9 抽头，2026-09-13 更正）
FIR_BANK = [
    (1785, 8003, 13193, 8002, 1785),
    (2319, 8011, 12109, 8010, 2319),
    (2806, 7951, 11253, 7952, 2806),
    (706, 3097, 7524, 10114, 7524, 3097, 706),
    (950, 3402, 7313, 9438, 7313, 3402, 950),
    (1200, 3646, 7104, 8870, 7102, 3646, 1200),
    (361, 1415, 3757, 6748, 8205, 6749, 3757, 1415, 361),
    (486, 1632, 3877, 6517, 7746, 6515, 3877, 1632, 486),
    (622, 1832, 3962, 6295, 7346, 6295, 3962, 1832, 622),
    (216, 753, 1985, 3967, 6011, 6904, 6011, 3967, 1985, 753, 216),
    (289, 889, 2134, 3986, 5800, 6572, 5800, 3986, 2134, 889, 289),
]

def oriented_filter_bank(img):
    """11 取向脊线匹配滤波。返回 (增强图, 每像素取向角)。

    每 θ：旋转图像 → 沿行方向与核相关（模板为单脊线截面凸起）→
    旋转回原坐标；逐像素取 |response| 最大者。
    """
    import cv2
    import numpy as np
    H, W = img.shape
    best = np.full((H, W), -1e18)
    best_ang = np.zeros((H, W))
    for i, taps in enumerate(FIR_BANK):
        theta = 180.0 * i / len(FIR_BANK)
        k = np.array(taps, np.float64) / sum(taps)
        M = cv2.getRotationMatrix2D((W / 2, H / 2), theta, 1.0)
        rot = cv2.warpAffine(img, M, (W, H), flags=cv2.INTER_LINEAR,
                             borderMode=cv2.BORDER_REPLICATE)
        # 行方向相关（沿旋转后的水平 = 沿原取向 θ）
        r = len(taps) // 2
        from numpy.lib.stride_tricks import sliding_window_view
        pad = np.pad(rot, ((0, 0), (r, r)), mode="edge")
        corr = sliding_window_view(pad, len(taps), axis=1) @ k
        # 旋转回原坐标（相关后宽度缩短，居中放置）
        resp = np.zeros_like(img)
        x0 = (W - corr.shape[1]) // 2
        resp[:, x0:x0 + corr.shape[1]] = corr
        Minv = cv2.getRotationMatrix2D((W / 2, H / 2), -theta, 1.0)
        resp = cv2.warpAffine(resp, Minv, (W, H), flags=cv2.INTER_LINEAR,
                              borderMode=cv2.BORDER_REPLICATE)
        upd = np.abs(resp) > best
        best = np.where(upd, np.abs(resp), best)
        best_ang = np.where(upd, theta, best_ang)
    return best, best_ang

def build_weights():
    """DLL 0x40130 起的 11 抽头金字塔核（峰值425那条）外积成 11x11。"""
    import numpy as np
    k425 = np.array([57, 118, 207, 308, 392, 425, 392, 308, 207, 118, 57], np.float64)
    k392 = np.array([53, 109, 191, 285, 362, 392, 362, 285, 191, 109, 53], np.float64)
    return np.outer(k425, k392) / 425.0

def load_pgm(p):
    import numpy as np
    d = p.read_bytes()
    pos, tok = 0, []
    # 头：4 个 token（P5 w h maxval），支持 '#' 注释行
    while len(tok) < 4:
        while pos < len(d) and d[pos:pos+1].isspace():
            pos += 1
        if pos < len(d) and d[pos:pos+1] == b"#":
            while pos < len(d) and d[pos:pos+1] != b"\n":
                pos += 1
            continue
        s = pos
        while pos < len(d) and not d[pos:pos+1].isspace():
            pos += 1
        tok.append(d[s:pos])
    if d[pos:pos + 2] == b"\r\n":
        pos += 2  # maxval 后的空白终止符，容忍 CRLF 头
    else:
        pos += 1
    if tok[0] != b"P5" or int(tok[3]) != 255:
        raise ValueError(f"{p}: 不是 8-bit PGM (P5/255)")
    w, h = int(tok[1]), int(tok[2])
    if w <= 0 or h <= 0:
        raise ValueError(f"{p}: 非法尺寸 {w}x{h}")
    raster = d[pos:pos + w * h]
    if len(raster) < w * h:
        raise ValueError(f"{p}: 像素数据不足（期望 {w*h}，实得 {len(raster)}）")
    return np.frombuffer(raster, np.uint8, w * h).reshape(h, w).astype(np.float64)

def preprocess(img):
    """平场归一化（减 15x15 局部均值，边缘 replicate）。"""
    import numpy as np
    from numpy.lib.stride_tricks import sliding_window_view
    pad = np.pad(img, 7, mode="edge")
    win = sliding_window_view(pad, (15, 15))
    flat = img - win.mean(axis=(2, 3))
    s = flat.std()
    return flat / (s + 1e-9)

def extract_features(img):
    """取向滤波器组版本：兴趣点取滤波响应极大值，方向取获胜取向。"""
    import numpy as np
    flat = preprocess(img)
    enhanced, orient_map = oriented_filter_bank(flat)

    # 兴趣点：增强响应 3x3 极大值 + 密度 NMS
    e = enhanced
    pts = []
    H, W = e.shape
    for y in range(6, H - 6):
        for x in range(6, W - 6):
            v = e[y, x]
            patch = e[y-1:y+2, x-1:x+2]
            if v < patch.max() or (v == patch.max() and patch.argmax() != 4):
                continue
            pts.append((x, y))
    pts.sort(key=lambda p: -e[p[1], p[0]])
    kept = []
    for x, y in pts:
        if all((x-kx)**2 + (y-ky)**2 >= 36 for kx, ky in kept):
            kept.append((x, y))
        if len(kept) >= MAX_FEATURES:
            break

    # 梯度（用于描述子直方图）
    gy, gx = np.gradient(enhanced)
    global W11
    W11 = W11 if W11 is not None else build_weights()
    binw = 360.0 / NBINS
    feats = []
    for x, y in kept:
        ang = np.degrees(np.arctan2(gy[y-5:y+6, x-5:x+6],
                                    gx[y-5:y+6, x-5:x+6])) % 360
        mag = np.sqrt(gx[y-5:y+6, x-5:x+6]**2 + gy[y-5:y+6, x-5:x+6]**2)
        w = W11 * mag
        dom = orient_map[y, x]                 # 获胜滤波取向（法向）
        rel = ((ang - dom) / binw).astype(int) % NBINS
        # 顶档描述子: 4x4 区域 x 32 方向bin = 512bit（64 字节）
        vals = np.zeros(512)
        for dy in range(4):
            for dx in range(4):
                sub_w = w[2*dy+(dy>1):2*dy+5+(dy>1), 2*dx+(dx>1):2*dx+5+(dx>1)]
                sub_r = rel[2*dy+(dy>1):2*dy+5+(dy>1), 2*dx+(dx>1):2*dx+5+(dx>1)]
                for b in range(NBINS):
                    vals[dy*128 + dx*32 + b] = sub_w[sub_r == b].sum()
        bits = vals > vals.sum() / 512.0
        feats.append((x, y, dom, bits))
    return feats

def popcount_hamming(a, b):
    if hasattr(a, "sum") and hasattr(b, "sum"):
        return int((a != b).sum())
    return sum(x != y for x, y in zip(a, b))

def match_score(f1, f2):
    """研究评分：Σ(128−h) 簇内贡献 − 原始 NN 未解释惩罚；非 C 数值对拍。"""
    if not (MIN_FEATURES <= len(f1) <= MAX_FEATURES
            and MIN_FEATURES <= len(f2) <= MAX_FEATURES):
        return 0, 0
    # Python features store winning filter angles in degrees, not C indices.
    if any(not math.isfinite(f[2]) or not 0 <= f[2] < 180 for fs in (f1, f2) for f in fs):
        return 0, 0

    best_h, best_j = [512] * len(f1), [-1] * len(f1)
    best_tied = [False] * len(f1)
    reverse_h, reverse_i = [512] * len(f2), [-1] * len(f2)
    reverse_tied = [False] * len(f2)
    for i, (_, _, _, d1) in enumerate(f1):
        for j, (_, _, _, d2) in enumerate(f2):
            h = popcount_hamming(d1, d2)
            if h < best_h[i]:
                best_h[i], best_j[i], best_tied[i] = h, j, False
            elif h == best_h[i]:
                best_tied[i] = True
            if h < reverse_h[j]:
                reverse_h[j], reverse_i[j], reverse_tied[j] = h, i, False
            elif h == reverse_h[j]:
                reverse_tied[j] = True

    # Filter BEFORE translation voting. Exact reciprocity allows each gallery
    # target at most one vote; a tie in either direction discards the pair.
    nn = [(f1[i][:3], f2[j], best_h[i]) for i, j in enumerate(best_j)
          if j >= 0 and best_h[i] <= HAMMING_BUDGET
          and not best_tied[i] and not reverse_tied[j] and reverse_i[j] == i]
    if len(nn) < MIN_MATCHED:
        return 0, 0

    from collections import Counter
    votes2 = Counter()
    for p, f2f, h in nn:
        votes2[((p[0] - f2f[0]) // 8, (p[1] - f2f[1]) // 8)] += 1
    (cbx, cby), _ = votes2.most_common(1)[0]
    cx, cy = cbx * 8 + 4, cby * 8 + 4
    inl = [(p, f2f, h) for p, f2f, h in nn
           if abs((p[0] - f2f[0]) - cx) <= POS_TOL_PX
           and abs((p[1] - f2f[1]) - cy) <= POS_TOL_PX]
    if len(inl) < MIN_MATCHED:
        return 0, 0
    dangs = Counter()
    for p, f2f, h in inl:
        dangs[(p[2] - f2f[2]) % 360] += 1
    mode_ang = dangs.most_common(1)[0][0]
    good = [(p, f2f, h) for p, f2f, h in inl
            if min((p[2] - f2f[2] - mode_ang) % 360,
                   360 - (p[2] - f2f[2] - mode_ang) % 360) <= ANGLE_TOL_DEG]
    if len(good) < MIN_MATCHED:
        return 0, 0
    score = sum(128 - h for _, _, h in good)
    # Preserve penalties for ALL raw forward NNs, including ambiguous and
    # over-budget pairs. As before, only all-distance-512 cases (j < 0) skip.
    for j, h in zip(best_j, best_h):
        if j >= 0 and h > 256:
            score -= h // 2
    return len(good), score

def _walsh_bits(word):
    """512-bit test descriptor whose pairwise Hamming distance is 256."""
    return tuple(bin((word + 1) & bit).count("1") % 2 == 1
                 for bit in range(512))

def _flip(bits, count):
    return tuple(not bit if i < count else bit for i, bit in enumerate(bits))

def _pairs(count):
    gallery, probe = [], []
    for i in range(count):
        x, y = 100 + (i % 12) * 12, 100 + (i // 12) * 12
        gallery.append((x, y, float(i % 11 * 180 // 11), _walsh_bits(i)))
        probe.append((x + 4, y + 4, float(i % 11 * 180 // 11), _walsh_bits(i)))
    return probe, gallery

def _scatter_tail(probe, gallery, first):
    for i in range(first, len(probe)):
        x, y, ang, bits = probe[i]
        probe[i] = (gallery[i][0] + 80 + 32 * i, gallery[i][1] + 80, ang, bits)

def _expect(probe, gallery, score, votes, label, reverse=True):
    got_votes, got_score = match_score(probe, gallery)
    if (got_score, got_votes) != (score, votes):
        raise AssertionError(f"{label}: got score={got_score} votes={got_votes}, "
                             f"expected {score}/{votes}")
    if reverse:
        rev_votes, rev_score = match_score(gallery, probe)
        if (rev_score, rev_votes) != (score, votes):
            raise AssertionError(f"{label} reversed: got {rev_score}/{rev_votes}, "
                                 f"expected {score}/{votes}")

def self_test():
    """Synthetic-only policy regressions; no image or template is read."""
    for count in (10, 121):
        probe, gallery = _pairs(11)
        if count > len(probe):
            probe = probe * (count // len(probe) + 1)
            probe = probe[:count]
        _expect(probe[:count], gallery, 0, 0, f"count {count}")
    probe, gallery = _pairs(11)
    _expect(probe, gallery, 11 * 128, 11, "perfect pairs")

    # Five probes reuse one gallery descriptor: scoring may not count five
    # votes for one template feature, even at distance 50 (old 5*78=390).
    zeros, ones = (False,) * 512, (True,) * 512
    gallery = [(100, 100, 0.0, zeros)]
    gallery += [(100 + i * 12, 200, 0.0, ones) for i in range(10)]
    probe = [(100 + i, 104, 0.0, _flip(zeros, 50 + i)) for i in range(5)]
    probe += [(100 + i * 12 + 80, 280, 0.0, ones) for i in range(6)]
    _expect(probe, gallery, 0, 0, "many-to-one", reverse=False)

    # Equidistant nearest neighbors in either direction are ambiguous.
    for reverse in (False, True):
        probe, gallery = _pairs(11)
        _scatter_tail(probe, gallery, 5)
        for i in range(5):
            if reverse:
                probe[5 + i] = (probe[5 + i][0], probe[5 + i][1], probe[5 + i][2],
                                probe[i][3])
            else:
                gallery[5 + i] = (gallery[5 + i][0], gallery[5 + i][1],
                                  gallery[5 + i][2], gallery[i][3])
        _expect(probe, gallery, 0, 0, "reverse tie" if reverse else "forward tie")

    # The Hamming budget is inclusive at 115 and strict above it.
    for budget, score, votes in ((HAMMING_BUDGET, 11 * (128 - HAMMING_BUDGET), 11),
                                 (HAMMING_BUDGET + 1, 0, 0)):
        probe, gallery = _pairs(11)
        gallery = [(x, y, a, _flip(b, budget)) for x, y, a, b in gallery]
        _expect(probe, gallery, score, votes, f"budget {budget}")

    # At least five independent reciprocal pairs must survive clustering.
    for first, score, votes in ((4, 0, 0), (5, 5 * 128, 5)):
        probe, gallery = _pairs(11)
        _scatter_tail(probe, gallery, first)
        _expect(probe, gallery, score, votes, f"pair floor {first}")

    # Raw-NN penalties survive correspondence filtering (C parity: -890/5).
    probe, gallery = _pairs(11)
    _scatter_tail(probe, gallery, 5)
    for i in range(11):
        one = tuple(bit == i for bit in range(512))
        gallery[i] = (gallery[i][0], gallery[i][1], gallery[i][2], one)
        bits = one if i < 5 else ones
        probe[i] = (probe[i][0], probe[i][1], probe[i][2], bits)
    _expect(probe, gallery, 5 * 128 - 6 * (511 // 2), 5, "unexplained penalty",
            reverse=False)

    print("egis_matcher self-test: OK (synthetic policy regressions)")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("gallery_dir", type=pathlib.Path, nargs="?")
    ap.add_argument("probe_dir", type=pathlib.Path, nargs="?")
    ap.add_argument("--self-test", action="store_true",
                    help="运行纯合成对应策略回归，不读取任何图像/模板")
    ap.add_argument("--threshold", type=int, default=244,
                    help="Python 独立刻度的历史单帧阈值（新对应策略下未经验证；"
                         "不等同于 C 驱动阈值 335）")
    ap.add_argument("--agree", type=int, default=150,
                    help="一致判定的单帧分数下限")
    ap.add_argument("--all-probes", action="store_true",
                    help="评估全部 probe；默认复现驱动：最多 6 个 probe，"
                         "首个通过即停")
    args = ap.parse_args()

    if args.self_test:
        self_test()
        return
    if not args.gallery_dir or not args.probe_dir:
        ap.error("gallery_dir 和 probe_dir 为必需参数（或用 --self-test）")

    gallery = [extract_features(load_pgm(p)) for p in sorted(args.gallery_dir.glob("gallery-*.pgm"))]
    gallery = [g for g in gallery if MIN_FEATURES <= len(g) <= MAX_FEATURES]
    print(f"画廊: {len(gallery)} 帧有足够特征")

    verdict = "NO-MATCH"
    probes = sorted(args.probe_dir.glob("probe-*.pgm"))
    if not args.all_probes:
        probes = probes[:6]      # driver EGIS0575_VERIFY_PROBE_FRAMES
    for p in probes:
        f = extract_features(load_pgm(p))
        scores = [match_score(f, g)[1] for g in gallery]
        best = max(scores) if scores else 0
        agree = sum(1 for s in scores if s >= args.agree)
        ok = best >= args.threshold and agree >= 2
        print(f"{p.name}: best={best} 一致帧={agree} {'✓' if ok else '✗'}")
        if ok:
            verdict = "MATCH"
            break                # driver finalizes on the first matching probe
    print(f"\n判定: {verdict}")

if __name__ == "__main__":
    main()
