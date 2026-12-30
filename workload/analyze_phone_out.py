# 分析手机批量测试结果（ppocr_phone 批量模式输出的 out.jsonl）。只用 Python 标准库，Windows 上直接跑。
#   python analyze_phone_out.py 结果.jsonl                        -> 各阶段耗时
#   python analyze_phone_out.py 结果.jsonl --labels labels.tsv    -> 再加每类号码的召回（labels.tsv：文件名\t号码,号码…）
#   python analyze_phone_out.py 关.jsonl 开.jsonl                 -> 对比两次（比如身份证/银行卡开关），列出结果不同的图
import json, sys, statistics as st

args = [a for a in sys.argv[1:] if not a.startswith("--")]
labels_path = sys.argv[sys.argv.index("--labels") + 1] if "--labels" in sys.argv else None
if labels_path in args:
    args.remove(labels_path)


def load(path):
    rows = {}
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if line:
            r = json.loads(line)
            rows[r["image"]] = r
    return rows


def kind_of(num):
    d = num.replace("*", "")
    if len(num) == 18 and (num[:17].replace("*", "").isdigit()):
        return "身份证"
    if len(num) == 11 and num.isdigit():
        return "手机号"
    return "银行卡/账号" if len(num) >= 12 else "其他"


def timing(name, rows):
    ok = [r for r in rows.values() if "error" not in r]
    print(f"\n===== {name}：{len(ok)} 张（读图失败 {len(rows) - len(ok)}）")
    fields = [("total_ms", "总耗时(检测+排序+识别)"), ("det_ms", "  检测"), ("det_pre", "    检测前处理"), ("det_post", "    检测后处理"),
              ("rank_ms", "  行排序(line_cls)"), ("rec_ms", "  识别"), ("rec_pre", "    识别前处理"),
              ("load_ms", "读图+解码(不在总耗时里)"), ("find_ms", "号码规则(不在总耗时里)")]
    print(f"{'阶段':<26}{'平均':>8}{'中位':>8}{'P90':>8}{'最大':>8}  ms")
    for k, label in fields:
        v = sorted(float(r.get(k, 0)) for r in ok)
        if not v:
            continue
        p90 = v[min(len(v) - 1, int(len(v) * 0.9))]
        print(f"{label:<26}{st.mean(v):>8.2f}{st.median(v):>8.2f}{p90:>8.2f}{v[-1]:>8.2f}")
    print(f"平均每张识别行数 {st.mean(r.get('n_rec', 0) for r in ok):.1f}（检测框 {st.mean(r.get('n_det', 0) for r in ok):.1f}）；"
          f"提前停止的图 {sum(r.get('stopped') is True for r in ok)} 张")
    found = {}
    for r in ok:
        for p in r.get("phones", []):
            found[p["k"]] = found.get(p["k"], 0) + 1
    print("找到的号码类型：", found or "无", f"；至少找到一个号码的图 {sum(bool(r.get('phones')) for r in ok)}/{len(ok)}")


def recall(name, rows, labels):
    """first 模式找到一个号码就停，所以按"每张图有没有找对一个号码"统计；分类按标注里第一个号码的类型"""
    stat, bad = {}, []
    for img, gold in labels.items():
        r = rows.get(img)
        pred = [p["n"].upper() for p in (r or {}).get("phones", [])]
        cat = kind_of(gold[0]) + "图" if gold else "无号码图"
        s = stat.setdefault(cat, [0, 0, 0, 0])   # 张数, 找对, 找错, 没找到
        s[0] += 1
        gset = {g.upper() for g in gold}
        if any(x in gset for x in pred):
            s[1] += 1
        elif pred:
            s[2] += 1; bad.append((img, "找错", gold, pred))
        else:
            s[3] += 1; bad.append((img, "没找到", gold, pred))
        wrong = [x for x in pred if x not in gset]
        if wrong and any(x in gset for x in pred):
            bad.append((img, "找对但另有多报", gold, wrong))
    print(f"\n----- {name}：按图统计（first 模式找到一个号码就停）")
    print(f"  {'类别':<12}{'张数':>5}{'找对':>5}{'找错':>5}{'没找到':>6}")
    for k, (n, ok, wr, no) in stat.items():
        print(f"  {k:<12}{n:>5}{ok:>5}{wr:>5}{no:>6}")
    for img, why, gold, pred in bad:
        print(f"  {why}: {img}  标注 {gold}  输出 {pred}")


rows_list = [(a, load(a)) for a in args]
labels = None
if labels_path:
    labels = {}
    for line in open(labels_path, encoding="utf-8"):
        f = line.rstrip("\n").split("\t")
        if not f[0] or f[0].startswith("文件"):
            continue
        # 两种标注格式：idbank_test 是"文件\t号码,号码"；phone_test 是"文件\t…\t…\t号码 号码"（第 4 列，可为空）
        nums = (f[3] if len(f) > 3 else "") if len(f) >= 4 else (f[1] if len(f) > 1 else "")
        labels[f[0].split("/")[-1]] = [x for x in nums.replace(" ", ",").split(",") if x]
for name, rows in rows_list:
    timing(name, rows)
    if labels:
        recall(name, {k.split("/")[-1]: v for k, v in rows.items()}, labels)

if len(rows_list) == 2:
    (na, a), (nb, b) = rows_list
    diff = []
    for img in a:
        if img in b:
            pa = [(p["n"], p["k"]) for p in a[img].get("phones", [])]
            pb = [(p["n"], p["k"]) for p in b[img].get("phones", [])]
            if pa != pb:
                diff.append((img, pa, pb))
    print(f"\n===== 对比：{na} vs {nb}，结果不同的图 {len(diff)} 张")
    for img, pa, pb in diff[:40]:
        print(f"  {img}\n      前者 {pa}\n      后者 {pb}")
    ta = st.mean(r["total_ms"] for r in a.values() if "error" not in r)
    tb = st.mean(r["total_ms"] for r in b.values() if "error" not in r)
    print(f"平均总耗时：{ta:.1f} ms → {tb:.1f} ms")
