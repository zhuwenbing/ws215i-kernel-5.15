#!/bin/bash
# ws215i 风扇/电源灯温控守护（阈值来自原厂 fan-led-control.sh）
T=/sys/class/hwmon/hwmon0
while true; do
  if [ -r "$T/temp2_input" ] && [ -r "$T/temp3_input" ]; then
    t1=$(cat "$T/temp2_input" 2>/dev/null || echo 0)
    t2=$(cat "$T/temp3_input" 2>/dev/null || echo 0)
    max=$t1
    [ "$t2" -gt "$max" ] && max=$t2
    c=$((max / 1000))
    if [ "$c" -ge 60 ]; then
      echo 100 > /proc/FAN_io 2>/dev/null
      echo "PWR_LED 3" > /proc/BOARD_io 2>/dev/null
    elif [ "$c" -ge 50 ]; then
      echo 75 > /proc/FAN_io 2>/dev/null
      echo "PWR_LED 2" > /proc/BOARD_io 2>/dev/null
    elif [ "$c" -ge 40 ]; then
      echo 50 > /proc/FAN_io 2>/dev/null
      echo "PWR_LED 1" > /proc/BOARD_io 2>/dev/null
    else
      echo 25 > /proc/FAN_io 2>/dev/null
      echo "PWR_LED 0" > /proc/BOARD_io 2>/dev/null
    fi
  else
    # 温度不可用时给出安全值
    echo 50 > /proc/FAN_io 2>/dev/null
    echo "PWR_LED 1" > /proc/BOARD_io 2>/dev/null
  fi
  sleep 5
done
