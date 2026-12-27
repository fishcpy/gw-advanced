# Input Device Configuration for gw_bezel_daemon virtual rotary encoder
# Matches SM-L705F stock detent_bezel.idc (30 detents/rev -> 4.774 ticks/rad,
# scalingFactor = -1.0 so CW/+REL_WHEEL -> negative AXIS_SCROLL -> scroll down).
# OPPO Watch X2 A.319 uses config_verticalScrollFactor = 0.125dp (0.2656px/count),
# so gw_bezel_daemon scales each Samsung detent into smooth 120Hz optical-crown
# micro-counts (100..560 counts/detent) with ABS_MISC fast-swipe recovery.
device.internal = 1
device.type = rotaryEncoder
device.res = 4.774
device.scalingFactor = -1.0
