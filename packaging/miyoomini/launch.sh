#!/bin/sh

export HOME="$(dirname "$0")"
cd "$HOME"
LOG_PATH="$HOME/rockbox.log"
# LOG_PATH=/dev/null

# CFW specific prep
if [ -d "/mnt/SDCARD/spruce" ]; then
    pidof audioserver >/dev/null || { LD_PRELOAD= audioserver >/dev/null 2>&1 & sleep 0.5; }

    export LD_PRELOAD="/customer/lib/libpadsp.so"
    export SDL_AUDIODRIVER=dsp
fi

if [ -d "/mnt/SDCARD/.tmp_update/onionVersion" ]; then
    touch /tmp/stay_awake
fi

echo ondemand > /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor

export LD_LIBRARY_PATH="/lib:/config/lib:/customer/lib:$LD_LIBRARY_PATH"
export SDL_MMIYOO_DOUBLE_BUFFER=1
freemma

./rockbox > "$LOG_PATH" 2>&1

# Cleanup
if [ -f "/tmp/stay_awake" ]; then
    rm "/tmp/stay_awake"
fi
