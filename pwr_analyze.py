# 分析 pwr_test.sh 的结果：python pwr_analyze.py pwr.log mark.log
# 功率 = 电压 × |电流|；空闲取 idle_start 后 10 s ~ run_start 和 run_end 后 10 s ~ idle2_end，识别取 run_start 后 5 s ~ run_end
import sys, statistics as st

pwr = []
for line in open(sys.argv[1] if len(sys.argv) > 1 else "pwr.log", encoding="utf-8", errors="ignore"):
    f = line.split()
    if len(f) == 3:
        try:
            pwr.append((int(f[0]), float(f[1]) / 1e6 * abs(float(f[2])) / 1000))
        except ValueError:
            pass
mark, n_img = {}, 0
for line in open(sys.argv[2] if len(sys.argv) > 2 else "mark.log", encoding="utf-8", errors="ignore"):
    f = line.split()
    if len(f) >= 2:
        mark[f[1]] = int(f[0])
        if f[1] == "run_end" and len(f) > 2:
            n_img = int(f[2])
need = ["idle_start", "run_start", "run_end", "idle2_end"]
miss = [k for k in need if k not in mark]
if miss:
    sys.exit(f"mark.log 缺少 {miss}：测试还没跑完，或中途被打断")


def avg(a, b):
    v = [p for t, p in pwr if a <= t < b]
    return (st.mean(v), len(v)) if v else (float("nan"), 0)


p_idle1, n1 = avg(mark["idle_start"] + 10, mark["run_start"])
p_run, n2 = avg(mark["run_start"] + 5, mark["run_end"])
p_idle2, n3 = avg(mark["run_end"] + 10, mark["idle2_end"])
p_idle = (p_idle1 * n1 + p_idle2 * n3) / max(1, n1 + n3)
T = mark["run_end"] - mark["run_start"]
dp = p_run - p_idle
print(f"采样点：空闲 {n1}+{n3} 个，识别 {n2} 个")
print(f"空闲功率          {p_idle:.3f} W（前 {p_idle1:.3f}，后 {p_idle2:.3f}）")
print(f"识别时功率        {p_run:.3f} W")
print(f"算法增加的功率    {dp:.3f} W")
if n_img:
    print(f"识别 {n_img} 张，用时 {T} s，每张 {T / n_img:.3f} s")
    print(f"每张增加的能耗    {dp * T / n_img:.3f} J（= W·s）")
    print(f"识别 1000 张约增加 {dp * T / n_img * 1000 / 3600:.3f} Wh")
if dp <= 0 or abs(p_idle1 - p_idle2) > 0.3:
    print("注意：识别功率不高于空闲，或前后空闲差很多——可能 USB 没拔、屏幕熄灭/亮度变了，或有其他程序在跑，这次结果不可信")
