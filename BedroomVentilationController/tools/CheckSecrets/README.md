# Check secrets.cfg and Wi-Fi

This diagnostic sketch prints `/secrets.cfg` from the Adafruit Metro ESP32-S3
SD card to Serial Monitor, then tries to join Wi-Fi with its `wifi_ssid` and
`wifi_password`. It reports success with the IP address and signal strength. On
failure it prints the Wi-Fi status and lists the networks the board can see.

**It prints your passwords in plain text.** Don't share the Serial Monitor output.

1. Insert the SD card with `secrets.cfg` and connect the Metro's USB-C port.
2. Open `CheckSecrets.ino` in Arduino IDE and select **Adafruit Metro ESP32-S3**.
3. Set **Tools → USB CDC On Boot → Enabled** for this sketch.
4. Upload, then open Serial Monitor at **115200 baud**. The sketch waits for
   Serial Monitor before it starts. Press reset to run it again.
5. Afterwards, restore **USB CDC On Boot → Disabled** and upload
   `BedroomVentilationController.ino` again.

Values are shown between brackets with their length, for example
`[MyNetwork] (9 characters)`, so stray spaces or characters are easy to spot.
The file is parsed the same way as by the controller firmware.
