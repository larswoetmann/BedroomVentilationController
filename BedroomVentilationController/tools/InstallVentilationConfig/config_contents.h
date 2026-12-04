#pragma once
static const char kConfig[] = R"VENTCFG(# Copy this file to the root of the SD card as ventilation.cfg.
# Times use 24-hour HH:MM format. Night time may span midnight.
night_start_time = 19:00
night_end_time = 06:00

# Dates use MM-DD. The end date is exclusive: 10-01 through 05-01 means
# winter mode applies from October 1 up to, but not including, May 1.
winter_start_date = 10-01
winter_end_date = 05-01

# Day Mode and Night Mode CTS400 settings: fan levels 1-4 (percent) and RTS,
# the wanted room-temperature setting. Values are whole numbers; the
# controller enforces no limits and the CTS400 unit rejects values it does
# not accept. The Day RTS value is applied during the Winter Period; the Night
# RTS value is always applied.
# Other CTS400 settings (SWT, DST, HHL, ...) live only in the CTS400 unit and
# are edited from the web page. Older files with swt/dst/... keys still load;
# those keys are ignored.
day_f1i = 20
day_f2i = 35
day_f3i = 55
day_f4i = 100
day_f1o = 25
day_f2o = 40
day_f3o = 60
day_f4o = 100
day_rts = 28
night_f1i = 20
night_f2i = 35
night_f3i = 55
night_f4i = 100
night_f1o = 25
night_f2o = 40
night_f3o = 60
night_f4o = 100
night_rts = 15

# Optional night-time cold-weather reduction. When enabled, the controller
# reads GT8 (outdoor air temperature) every 15 minutes during night mode and
# subtracts the calculated percentage points from every Night Mode fan level.
# Example: with 10.0 and 2.5, an outdoor temperature of 8.0 C reduces each
# night level by 5 percentage points. Omit both settings to disable this.
# night_temperature_threshold_c = 10.0
# night_ventilation_reduction_per_degree = 2.5

# Optional static network configuration. Uncomment and replace all four values
# to disable DHCP. Restart the controller after changing network settings.
# static_ip = 192.168.1.42
# static_gateway = 192.168.1.1
# static_subnet = 255.255.255.0
# static_dns = 192.168.1.1
)VENTCFG";
