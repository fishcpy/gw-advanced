# Input Device Configuration for gw_bezel_daemon virtual rotary encoder
# Uses high-sensitivity resolution (device.res = 0.5 vs stock 3.82 = ~7.6x base gain)
# paired with live-configurable tick multiplier (1x..10x) in gw_bezel_daemon.
device.internal = 1
device.type = rotaryEncoder
device.res = 0.5
device.scalingFactor = -1.0
