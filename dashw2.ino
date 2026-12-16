/* dashw2 - Raspberry Pi Pico 2W web dashboard
 * Port of esp32 c3dash (WiFi dashboard, GPIO/PWM/ADC control, file storage,
 * web shell). No BLE, no OLED, no OTA.
 *
 * All application logic is plain C in src/. This sketch only exists so the
 * Arduino build system has an entry point; setup()/loop() live in src/main.cpp.
 *
 * NOTE: Arduino requires the main .ino to match the folder name, so this
 * file must stay named <folder>.ino. Kept in sync with dash2.ino.
 */
