# Bedroom Ventilation Controller

An ESP32-S3 controller for automating a Nilan CTS400 ventilation unit.

## TODO

- send email on alarms
- send email if bypass is closed in the night

## Features

- Switches automatically between day and night ventilation schedules.
- Interprets schedule times in Danish local time (Europe/Copenhagen), automatically switching between CET and CEST. The Local Control Page shows the controller's local clock.
- Loads the schedule, winter period, and Day Mode / Night Mode CTS400 settings from `/ventilation.cfg` on an SD card.
- Supports separate Day Mode and Night Mode values for supply and extract fan levels 1–4 and RTS.
- Writes the mode's CTS400 values only when Day Mode or Night Mode begins at its scheduled time; startup, restarts, and error recovery do not rewrite them; the Day Mode RTS value is applied during the Winter Period.
- Serves a local web page that shows controller status and live Nilan CTS400 readings.
- Lists every CTS400 setting (code, name, value) read live from the unit; edit any values and press **Update** to send only the changed ones. Fan level and RTS edits are temporary and are reset at the next mode change. Other settings live only in the CTS400 unit.
- Enforces no min/max limits on CTS400 values beyond whole numbers; the unit's reply decides whether a value is accepted.
- Sends an email listing each changed setting (old → new, success or failure) after an update.
- Can use DHCP by default or an optional static IP address, gateway, subnet mask, and DNS server.
- Optionally reduces night fan levels as outdoor temperature falls below a configurable threshold.
- Refreshes the temperature-based night fan adjustment every 15 minutes.
- Synchronizes time via NTP and sends email notifications after configuration changes or failures.
- Includes [`ventilation.cfg.example`](ventilation.cfg.example) as an SD-card configuration template.

## Deploying

### 1. Prepare the Arduino environment

Install Arduino IDE 2 and install the **esp32 by Espressif Systems** board package. Select the ESP32-S3 board that matches the controller hardware (the generic starting point is **ESP32S3 Dev Module**).

Install `EMailSender` through Arduino IDE's Library Manager. USB host serial support comes from the ESP32 Arduino core; do not install the older external `USBHostSerial` library, because it conflicts with the core's `USBHostSerialClass`.

The controller uses the ESP32-S3 USB-OTG interface to communicate with the Nilan USB serial adapter. Set **Tools → USB Mode** to **USB-OTG (TinyUSB)** and **Tools → USB CDC On Boot** to **Disabled**; the USB host cannot start when the native USB device stack owns the OTG peripheral.

### 2. Add credentials to the SD card

Wi-Fi and email credentials are read at startup from `/secrets.cfg` on the SD card; they are never compiled into the firmware. This matters because release binaries in `latest-release/` are published in this public repository for OTA updates, and anything compiled in can be extracted from them.

Copy [`secrets.cfg.example`](BedroomVentilationController/secrets.cfg.example) to the root of the SD card as `secrets.cfg` and fill in the Wi-Fi name and password, the SMTP sender address, password, and host, and the recipient address. `email_smtp_port` and `email_sender_name` are optional. Never commit the real file. A missing or invalid `secrets.cfg` gives the same one-blink configuration error as a bad `ventilation.cfg`.

### 3. Prepare the SD card

Copy [`ventilation.cfg.example`](ventilation.cfg.example) to the root of a FAT-formatted SD card and rename it to `ventilation.cfg`. Set every required Day Mode, Night Mode, and individual CTS400 value before inserting the card.

The controller uses DHCP by default. To use a fixed address, uncomment and set all four `static_*` settings. Choose an unused IP address on the local network, and restart the controller after changing network settings.

### 4. Connect and upload

Connect the SD card using the SPI wiring expected by the ESP32 board, and connect the Nilan USB serial device to the ESP32-S3 USB-OTG host port. Select the board and upload port in Arduino IDE, then upload `BedroomVentilationController.ino`.

On first boot, the controller reads the SD configuration, joins Wi-Fi, synchronizes its clock, and starts the web server. A missing or invalid `ventilation.cfg` or `secrets.cfg` causes a one-blink error pattern and the controller retries loading them once per minute.

### 5. Open the web page

Find the controller's IP address in the router's DHCP-client list, then open `http://<controller-ip>/`. The page displays current CTS400 readings and settings, can update the SD-card configuration directly, and can send changed CTS400 settings to the unit. The page does not refresh automatically; reload it to see fresh readings.

The web page has no authentication. Keep the controller on a trusted local network and do not expose it directly to the internet.


## Tested board configuration

- Board: Adafruit Metro ESP32-S3
- ESP32 Arduino core: 3.3.3
- USB Mode: USB-OTG (TinyUSB)
- USB CDC On Boot: Disabled
- Upload Mode: UART0 / Hardware CDC
- USBHostSerial: 0.2.0

The Nilan USB host connection was verified with ESP32 core 3.3.3. Newer core
versions may change USB host behavior and should be hardware-tested before use.

status values: [day, night, error_network, error_nilan]
status = day
startNightTime = 19:00
stopNightTime = 05:00
nightInletProcent = 55
nightExhaustProcent = 60
winterModeStartDate = 01/09 
winterModeStopDate = 01/05
fanLevel1DayInletProcent = 20
fanLevel1DayExhaustProcent = 25
fanLevel2DayInletProcent = 35
fanLevel2DayExhaustProcent = 40
fanLevel3DayInletProcent = 50
fanLevel3DayExhaustProcent = 55


setup:
  connect to wifi
    if error set status to error_network
  set time
    if error set status to error_network
  close wifi
  if no error then run StopNight

loop:
  if status is day then check if it is time to start night and if it is run StartNight
  if status is night then check if it is time to stop night and if it is run StopNight
  if status is error_network then blink 2 times
  if status is error_nilan then blink 4 times
  enter light sleep for 15 minutes

StartNight:
  connect to nilan
  set "Wanted indoor temperature" to 15
  set inlet procent for Fan level 1, Fan level 2 and Fan level 3 to nightInletProcent 
  set exhaust procent for Fan level 1, Fan level 2 and Fan level 3 to nightExhaustProcent 
  if possible set all at the same time 
  if any errors then set status to error_nilan else set status to night

StopNight:
  connect to nilan
  if current date is in wintermode periode set "Wanted indoor temperature" to 25
  set inlet procent and exhaust procent for Fan level 1, Fan level 2 and Fan level 3 to the day levels
  if possible set all at the same time 
  if any errors then set status to error_nilan else set status to day
