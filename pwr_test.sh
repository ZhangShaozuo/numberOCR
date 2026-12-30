#!/bin/sh
# 手机上测识别功耗：等你拔线 60 s -> 空闲 120 s -> 连续识别 RUN 秒 -> 空闲 60 s，
# 全程每秒记一次电池电压、电流（hidumper），结束后插回 USB 取回 pwr.log、mark.log。
# 用法：sh pwr_test.sh [测试集 idbank_test] [身份证 1/0] [银行卡 1/0] [识别秒数 300]
cd /data/local/tmp/ppocr || exit 1
SET=${1:-idbank_test}; ID=${2:-1}; BANK=${3:-1}; RUN=${4:-300}
mkdir pwr_lock 2>/dev/null || { echo "already running (delete pwr_lock if not)"; exit 1; }
[ -s "$SET/list.txt" ] || { echo "no test set: $SET/list.txt"; rmdir pwr_lock; exit 2; }
rm -f pwr.log mark.log pwr_stop

# 把测试集重复 40 遍，一次运行处理很多张，减少反复加载模型的开销
: > "$SET/rep.txt"; i=0
while [ $i -lt 40 ]; do cat "$SET/list.txt" >> "$SET/rep.txt"; i=$((i+1)); done

# 不让屏幕熄灭（不支持的系统上这两条会静默失败，请把系统的自动锁屏时间调到最长）
power-shell wakeup >/dev/null 2>&1
power-shell timeout -o 3600000 >/dev/null 2>&1

# 采样：每秒一次，时间 电压(uV) 电流(mA)
( while [ ! -f pwr_stop ]; do
    o=$(hidumper -s 3302 -a -i)
    v=$(echo "$o" | grep -m1 "voltage" | cut -d: -f2)
    c=$(echo "$o" | grep -m1 "nowCurrent" | cut -d: -f2)
    echo "$(date +%s) $v $c" >> pwr.log
    sleep 1
  done ) &

echo "$(date +%s) wait_unplug" >> mark.log; sleep 60
echo "$(date +%s) idle_start" >> mark.log; sleep 120
echo "$(date +%s) run_start" >> mark.log
end=$(( $(date +%s) + RUN )); n=0
while [ "$(date +%s)" -lt $end ]; do
  ./ppocr_phone det.ms rec.ms keys.txt "$SET/rep.txt" "$SET/pwr_out.jsonl" 4 first splitmid line_cls.ms 0.05 - 0.3 10 $ID $BANK > /dev/null 2>&1
  k=$(grep -c image "$SET/pwr_out.jsonl"); n=$((n+k))
done
echo "$(date +%s) run_end $n" >> mark.log
sleep 60
echo "$(date +%s) idle2_end" >> mark.log
touch pwr_stop; sleep 3; rm -f pwr_stop "$SET/rep.txt" "$SET/pwr_out.jsonl"
power-shell timeout -r >/dev/null 2>&1
rmdir pwr_lock
echo done
