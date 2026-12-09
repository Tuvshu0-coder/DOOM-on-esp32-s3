/*******************************************************************************
 * DOOM on VIEWE UEDX17320019E-WB-A (ESP32-S3, 1.9" 320x170, 8MB PSRAM, 16MB flash)
 * Engine: doomgeneric (src/doomgeneric, GPLv2).
 *
 * - The WAD is read from the "wad" flash partition (see partitions.csv / README).
 * - Input comes over ESP-NOW (WiFi broadcast) from the controller_bridge ESP32 (PS4 DualShock 4).
 * - Doom draws 320x200; it is squashed to 320x170 to fill the screen.
 ******************************************************************************/

#include <Arduino_GFX_Library.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "esp_partition.h"
#include "esp_vfs.h"
#include <WiFi.h>
#include <esp_now.h>
#include "src/doomgeneric/doomgeneric.h"
#include "src/doomgeneric/doomkeys.h"

// Doom needs a deeper stack than the default 8 KB loop task.
SET_LOOP_TASK_STACK_SIZE(32 * 1024);

#define SCREEN_WIDTH  320
#define SCREEN_HEIGHT 170
#define TFT_BL        38

#define PAD_TIMEOUT_MS 500   // no packet for this long = release every key
#define STICK_DEADZONE 50    // of 127

// Use "doom2.wad" if you flashed DOOM II: Doom picks the game from this name.
#define WAD_NAME "doom1.wad"

// ---- Display (fixed for this board) -------------------------------------------------------------

Arduino_DataBus *displayBus = new Arduino_ESP32SPI(11 /* DC */, 10 /* CS */, 12 /* SCK */, 13 /* MOSI */, GFX_NOT_DEFINED);
// The panel is a GC9307; the GC9A01 driver with these offsets is what the vendor uses.
Arduino_GFX *display = new Arduino_GC9A01(displayBus, 1 /* RST */, 1 /* landscape */, true /* IPS */,
                                          170, 320, 35, 0, 35, 0);

// Palette state from i_video.c (CMAP256 build, see build_opt.h).
struct DoomColor { uint32_t b : 8, g : 8, r : 8, a : 8; };
extern "C" unsigned int palette_changed;
extern "C" DoomColor colors[256];
extern "C" int key_menu_confirm, key_nextweapon, key_prevweapon;

static uint16_t palette565[256];
static uint16_t *frame;
static uint8_t sourceRow[SCREEN_HEIGHT];

static void haltWithMessage(const char *message) {
  Serial.println(message);
  display->fillScreen(0x0000);
  display->setTextColor(0xF800);
  display->setTextSize(2);
  display->setCursor(4, 4);
  display->println("DOOM can't start:");
  display->setTextColor(0xFFFF);
  display->setTextSize(1);
  display->println(message);
  while (true) delay(1000);
}

// ---- WAD from flash, exposed as the file /wad/<anything> so Doom's normal fopen() works -----------

static const uint8_t *wadData;
static size_t wadSize;
static size_t wadPos[4];
static bool wadIsOpen[4];

static int wadOpen(const char *, int flags, int) {
  if ((flags & O_ACCMODE) != O_RDONLY) { errno = EROFS; return -1; }
  for (int fd = 0; fd < 4; fd++) {
    if (!wadIsOpen[fd]) { wadIsOpen[fd] = true; wadPos[fd] = 0; return fd; }
  }
  errno = ENFILE;
  return -1;
}

static ssize_t wadRead(int fd, void *dst, size_t size) {
  size_t left = wadSize - wadPos[fd];
  if (size > left) size = left;
  memcpy(dst, wadData + wadPos[fd], size);
  wadPos[fd] += size;
  return size;
}

static off_t wadSeek(int fd, off_t offset, int whence) {
  off_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (off_t)wadPos[fd] : (off_t)wadSize;
  off_t pos = base + offset;
  if (pos < 0 || pos > (off_t)wadSize) { errno = EINVAL; return -1; }
  wadPos[fd] = pos;
  return pos;
}

static int wadClose(int fd) { wadIsOpen[fd] = false; return 0; }

static int wadStat(int, struct stat *st) {
  memset(st, 0, sizeof(*st));
  st->st_mode = S_IFREG | 0444;
  st->st_size = wadSize;
  return 0;
}

static const char *mountWad() {
  const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "wad");
  if (!part) return "No 'wad' partition. Set Flash Size to 16MB and keep partitions.csv next to the .ino.";

  // Header: "IWAD"/"PWAD", lump count, directory offset. The file ends at the last lump or directory.
  uint8_t header[12];
  esp_partition_read(part, 0, header, sizeof(header));
  if (memcmp(header, "IWAD", 4) && memcmp(header, "PWAD", 4)) return "No WAD in flash. Flash doom1.wad to 0x400000 (see README).";
  uint32_t lumpCount, dirOffset;
  memcpy(&lumpCount, header + 4, 4);
  memcpy(&dirOffset, header + 8, 4);
  if ((uint64_t)dirOffset + (uint64_t)lumpCount * 16 > part->size) return "WAD is corrupt or bigger than the 12 MB partition.";
  wadSize = dirOffset + lumpCount * 16;
  for (uint32_t i = 0; i < lumpCount; i++) {
    uint32_t lump[2];  // file position, size
    esp_partition_read(part, dirOffset + i * 16, lump, sizeof(lump));
    if ((uint64_t)lump[0] + lump[1] > part->size) return "WAD is corrupt (lump past end of partition).";
    if (lump[0] + lump[1] > wadSize) wadSize = lump[0] + lump[1];
  }

  spi_flash_mmap_handle_t handle;
  if (esp_partition_mmap(part, 0, wadSize, SPI_FLASH_MMAP_DATA, (const void **)&wadData, &handle) != ESP_OK)
    return "Could not memory-map the WAD.";

  esp_vfs_t vfs = {};
  vfs.flags = ESP_VFS_FLAG_DEFAULT;
  vfs.open = wadOpen;
  vfs.read = wadRead;
  vfs.lseek = wadSeek;
  vfs.close = wadClose;
  vfs.fstat = wadStat;
  if (esp_vfs_register("/wad", &vfs, nullptr) != ESP_OK) return "Could not register /wad.";
  Serial.printf("WAD: %u bytes, %u lumps\n", (unsigned)wadSize, (unsigned)lumpCount);
  return nullptr;
}

// ---- Controller (packets from controller_bridge) ------------------------------------------------

// Packet: 0xA5, buttons lo, buttons hi, LX, LY, RX, RY (int8, Y up = +), XOR of bytes 1..6.
enum {
  PAD_UP = 1 << 0, PAD_DOWN = 1 << 1, PAD_LEFT = 1 << 2, PAD_RIGHT = 1 << 3,
  PAD_SQUARE = 1 << 4, PAD_CROSS = 1 << 5, PAD_CIRCLE = 1 << 6, PAD_TRIANGLE = 1 << 7,
  PAD_L1 = 1 << 8, PAD_R1 = 1 << 9, PAD_L2 = 1 << 10, PAD_R2 = 1 << 11,
  PAD_SHARE = 1 << 12, PAD_OPTIONS = 1 << 13,
};

#define KEY_NEXT_WEAPON ']'
#define KEY_PREV_WEAPON '['

// Doom key for each bit of the "held keys" mask built in heldKeys().
static const uint8_t doomKeys[] = {
  KEY_UPARROW, KEY_DOWNARROW, KEY_LEFTARROW, KEY_RIGHTARROW, KEY_STRAFE_L, KEY_STRAFE_R,
  KEY_FIRE, KEY_USE, KEY_ENTER, KEY_RSHIFT, KEY_TAB, KEY_ESCAPE, KEY_NEXT_WEAPON, KEY_PREV_WEAPON,
};

static uint32_t heldKeys(uint16_t b, int8_t lx, int8_t ly) {
  bool keys[] = {
    (b & PAD_UP) || ly > STICK_DEADZONE,               // forward / menu up
    (b & PAD_DOWN) || ly < -STICK_DEADZONE,            // back / menu down
    (b & PAD_LEFT) != 0,                               // turn left (right stick turns via turnSpeed)
    (b & PAD_RIGHT) != 0,                              // turn right
    lx < -STICK_DEADZONE,                              // strafe left
    lx > STICK_DEADZONE,                               // strafe right
    (b & (PAD_R2 | PAD_R1)) != 0,                      // fire
    (b & PAD_CROSS) != 0,                              // use
    (b & PAD_CROSS) != 0,                              // menu select / confirm
    (b & (PAD_SQUARE | PAD_L2)) != 0,                  // run
    (b & PAD_TRIANGLE) != 0,                           // automap
    (b & PAD_OPTIONS) != 0,                            // menu
    (b & PAD_CIRCLE) != 0,                             // next weapon
    (b & PAD_L1) != 0,                                 // previous weapon
  };
  uint32_t mask = 0;
  for (size_t i = 0; i < sizeof(keys); i++) mask |= (uint32_t)keys[i] << i;
  return mask;
}

static uint32_t keysNow, keysSent, lastPacketMs;

// Right stick -> Doom mouse turning: analog and instant, unlike turn keys, which turn slowly for 6 tics.
#define TURN_DEADZONE 12
#define TURN_MAX      160  // x8 = 1280 angle units/tic, Doom's fast keyboard turn
static int turnSpeed;

static int stickToTurn(int8_t rx) {
  int d = abs(rx) - TURN_DEADZONE;
  if (d <= 0) return 0;
  int speed = TURN_MAX * d * d / ((127 - TURN_DEADZONE) * (127 - TURN_DEADZONE));  // squared: fine aim near center
  return rx > 0 ? speed : -speed;
}

struct DoomEvent { int type, data1, data2, data3, data4; };  // event_t, d_event.h
extern "C" void D_PostEvent(DoomEvent *ev);
#define DOOM_EV_MOUSE 2

// ESP-NOW receive runs on the WiFi task (core 0); Doom reads on core 1.
static portMUX_TYPE padLock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t padPacket[8];
static bool padNew;
static uint32_t packetsSeen, lastPacketAtMs, maxPacketGapMs;
static uint32_t framesDrawn, pushMicros;  // perf check

static void onPadPacket(const uint8_t *, const uint8_t *data, int len) {
  // Other ESP-NOW broadcasts nearby fail the length, header or checksum check.
  if (len != 8 || data[0] != 0xA5) return;
  uint8_t check = 0;
  for (int i = 1; i < 7; i++) check ^= data[i];
  if (check != data[7]) return;
  portENTER_CRITICAL(&padLock);
  memcpy(padPacket, data, 8);
  padNew = true;
  packetsSeen++;
  uint32_t now = millis();
  if (lastPacketAtMs && now - lastPacketAtMs > maxPacketGapMs) maxPacketGapMs = now - lastPacketAtMs;
  lastPacketAtMs = now;
  portEXIT_CRITICAL(&padLock);
}

static void pollController() {
  static uint32_t lastReportMs;
  if (millis() - lastReportMs > 5000) {  // link check, shows on the USB serial port
    printf("controller link: %u packets, max gap %u ms | %.1f fps, screen push %u ms/frame\n",
           (unsigned)packetsSeen, (unsigned)maxPacketGapMs, framesDrawn * 1000.0 / (millis() - lastReportMs),
           framesDrawn ? (unsigned)(pushMicros / framesDrawn / 1000) : 0);
    maxPacketGapMs = 0;
    framesDrawn = 0;
    pushMicros = 0;
    lastReportMs = millis();
  }
  uint8_t packet[8];
  portENTER_CRITICAL(&padLock);
  bool fresh = padNew;
  memcpy(packet, padPacket, 8);
  padNew = false;
  portEXIT_CRITICAL(&padLock);
  if (fresh) {
    keysNow = heldKeys(packet[1] | packet[2] << 8, (int8_t)packet[3], (int8_t)packet[4]);
    turnSpeed = stickToTurn((int8_t)packet[5]);
    lastPacketMs = millis();
  }
  if (millis() - lastPacketMs > PAD_TIMEOUT_MS) keysNow = 0, turnSpeed = 0;
}

// ---- doomgeneric platform functions -------------------------------------------------------------

void DG_Init() {}

void DG_DrawFrame() {
  static bool controlsSet = false;
  if (!controlsSet) {  // after Doom's own defaults are loaded
    key_menu_confirm = KEY_ENTER;  // Cross answers "are you sure?" prompts
    key_nextweapon = KEY_NEXT_WEAPON;
    key_prevweapon = KEY_PREV_WEAPON;
    controlsSet = true;
  }
  if (palette_changed) {
    for (int i = 0; i < 256; i++)
      palette565[i] = (colors[i].r & 0xF8) << 8 | (colors[i].g & 0xFC) << 3 | colors[i].b >> 3;
    palette_changed = 0;
  }
  for (int y = 0; y < SCREEN_HEIGHT; y++) {
    const uint8_t *src = DG_ScreenBuffer + sourceRow[y] * DOOMGENERIC_RESX;
    uint16_t *dst = frame + y * SCREEN_WIDTH;
    for (int x = 0; x < SCREEN_WIDTH; x++) dst[x] = palette565[src[x]];
  }
  uint32_t start = micros();
  display->draw16bitRGBBitmap(0, 0, frame, SCREEN_WIDTH, SCREEN_HEIGHT);
  pushMicros += micros() - start;
  framesDrawn++;
}

void DG_SleepMs(uint32_t ms) { delay(ms); }

uint32_t DG_GetTicksMs() { return millis(); }

int DG_GetKey(int *pressed, unsigned char *key) {
  pollController();
  uint32_t changed = keysNow ^ keysSent;
  if (!changed) {
    // Doom drains keys once per tic, so this runs once per tic: post that tic's turn.
    if (turnSpeed) {
      DoomEvent ev = {DOOM_EV_MOUSE, 0, turnSpeed, 0, 0};
      D_PostEvent(&ev);
    }
    return 0;
  }
  int bit = __builtin_ctz(changed);
  keysSent ^= 1u << bit;
  *pressed = (keysNow >> bit) & 1;
  *key = doomKeys[bit];
  return 1;
}

void DG_SetWindowTitle(const char *) {}

// ---- Arduino ------------------------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_STA);  // ESP-NOW only; not joined to any network
  WiFi.setSleep(false);  // power save sleeps the radio between beacons and drops most controller packets
  if (esp_now_init() != ESP_OK) Serial.println("ESP-NOW failed to start");
  esp_now_register_recv_cb(onPadPacket);

  display->begin(80000000);
  display->invertDisplay(true);
  display->fillScreen(0x0000);
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  if (!psramFound()) haltWithMessage("PSRAM not found. Set Tools > PSRAM to OPI PSRAM.");

  size_t frameBytes = SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(uint16_t);
  frame = (uint16_t *)heap_caps_malloc(frameBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!frame) frame = (uint16_t *)heap_caps_malloc(frameBytes, MALLOC_CAP_SPIRAM);
  if (!frame) haltWithMessage("Out of memory for the frame buffer.");
  for (int y = 0; y < SCREEN_HEIGHT; y++) sourceRow[y] = y * DOOMGENERIC_RESY / SCREEN_HEIGHT;

  const char *error = mountWad();
  if (error) haltWithMessage(error);

  static char *args[] = {(char *)"doom", (char *)"-iwad", (char *)"/wad/" WAD_NAME};
  doomgeneric_Create(3, args);
}

void loop() {
  doomgeneric_Tick();
}
