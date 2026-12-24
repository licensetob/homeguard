#!/bin/sh
# OpenIPC initial config for Xiaomi MJSXJ09CM (IPC029B03, SSC323/I6B0, SC3338, SSW101B)
# NOTE: Do NOT set backlightPin=14 (GPIO 14 resets the SSW101B Wi-Fi chip!)
cli -s .isp.sensorConfig /etc/sensors/sc3338.bin
cli -s .video0.codec h264
cli -s .video0.size 2304x1296
cli -s .video0.fps 20
cli -s .jpeg.enabled true
cli -s .jpeg.size 1280x720
cli -s .audio.enabled true
cli -s .audio.speakerPin 15
cli -s .audio.outputEnabled true
cli -s .audio.outputVolume 80
cli -s .audio.volume 80
cli -s .audio.codec opus
cli -s .nightMode.irCutPin1 79
cli -s .nightMode.irCutPin2 78

fw_setenv sensor sc3338
fw_setenv soc ssc333
fw_setenv wlandev ssw101b-mjsxj09cm-b03

exit 0
