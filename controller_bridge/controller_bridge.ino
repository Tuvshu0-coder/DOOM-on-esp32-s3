/*******************************************************************************
 * PS4 DualShock 4 -> UART bridge for the DOOM ESP32-S3 screen.
 * Runs on an original ESP32 (needs Bluetooth Classic; the S3 only has BLE).
 *
 * Every 20 ms it sends one 8-byte packet on GPIO17 (TX):
 *   0xA5, buttons lo, buttons hi, LX, LY, RX, RY, XOR of bytes 1..6
 * Sticks are int8 (-128..127, up = +). Button bits: see the list in loop().
 * While no controller is connected it sends all zeros, so the S3 releases every key.
 *
 * Wiring: this GPIO17 -> S3 GPIO18, GND -> GND.
 ******************************************************************************/

#include "src/PS4Controller/PS4Controller.h"  // PS4-esp32 2.1 (aed3), the version that connected before
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"

#if !CONFIG_IDF_TARGET_ESP32
#error "Set Tools > Board to 'ESP32 Dev Module'. The DualShock 4 needs Bluetooth Classic, which only the original ESP32 has (not S2/S3/C3)."
#endif

// The MAC your DualShock 4 is paired to (the one SixaxisPairTool shows as "Current Master").
// Leave "" to use this ESP32's own Bluetooth MAC instead (printed at boot): then write that MAC
// into the controller with SixaxisPairTool.
#define PS4_HOST_MAC ""

#define TX_PIN 17
#define RX_PIN 16  // unused, Serial2 just needs one
#define SEND_EVERY_MS 20

static void removePairedDevices() {
  uint8_t paired[20][6];
  int count = esp_bt_gap_get_bond_device_num();
  esp_bt_gap_get_bond_device_list(&count, paired);
  for (int i = 0; i < count; i++) esp_bt_gap_remove_bond_device(paired[i]);
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(115200, SERIAL_8N1, RX_PIN, TX_PIN);

  if (strlen(PS4_HOST_MAC) ? PS4.begin(PS4_HOST_MAC) : PS4.begin()) {
    removePairedDevices();  // stale bonds stop the DS4 from reconnecting
    const uint8_t *mac = esp_bt_dev_get_address();
    Serial.printf("Bluetooth MAC: %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    Serial.println("Press the PS button on the controller.");
  } else {
    Serial.println("Bluetooth failed to start");
  }
}

void loop() {
  static bool wasConnected = false;
  bool connected = PS4.isConnected();
  if (connected != wasConnected) {
    Serial.println(connected ? "Controller connected" : "Controller disconnected");
    wasConnected = connected;
  }

  uint8_t packet[8] = {0xA5};
  if (connected) {
    uint16_t buttons =
      PS4.Up() << 0 | PS4.Down() << 1 | PS4.Left() << 2 | PS4.Right() << 3 |
      PS4.Square() << 4 | PS4.Cross() << 5 | PS4.Circle() << 6 | PS4.Triangle() << 7 |
      PS4.L1() << 8 | PS4.R1() << 9 | PS4.L2() << 10 | PS4.R2() << 11 |
      PS4.Share() << 12 | PS4.Options() << 13 | PS4.L3() << 14 | PS4.R3() << 15;
    // Diagonals are reported separately by the library; fold them into the 4 directions.
    if (PS4.UpLeft()) buttons |= 1 << 0 | 1 << 2;
    if (PS4.UpRight()) buttons |= 1 << 0 | 1 << 3;
    if (PS4.DownLeft()) buttons |= 1 << 1 | 1 << 2;
    if (PS4.DownRight()) buttons |= 1 << 1 | 1 << 3;
    packet[1] = buttons;
    packet[2] = buttons >> 8;
    packet[3] = PS4.LStickX();
    packet[4] = PS4.LStickY();
    packet[5] = PS4.RStickX();
    packet[6] = PS4.RStickY();
  }
  for (int i = 1; i < 7; i++) packet[7] ^= packet[i];
  Serial2.write(packet, sizeof(packet));
  delay(SEND_EVERY_MS);
}
