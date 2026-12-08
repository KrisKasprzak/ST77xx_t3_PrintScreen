/*
  Touch paint + screen capture for an ST7796 (320 x 480) with an FT6336U
  capacitive touch controller, on a Teensy.

  Paint code adapted from the Adafruit_ILI9341 "touchpaint" example
  (Limor Fried / Ladyada for Adafruit Industries, MIT license).

  Along the top: color boxes, then the buttons  [ < ] [ > ] [ Clear ] [ Capture ]

  - Drag a finger on the screen to draw, tap a color box to change color
  - "Capture" saves the screen to the next free file on the SD card
    (Image_000.BMP, Image_001.BMP, ...) and draws it back from the card
  - "<" and ">" load the previous / next saved file onto the screen (wrapping
    around). The first press opens the newest ("<") or the oldest (">") file.
    The file name shows on the Capture button for a moment. You can keep
    painting on a loaded file; Capture saves it as a new file, the original
    is not changed. Loading a file replaces the drawing on the screen, so
    capture anything you want to keep first
  - "Clear" starts again with a blank screen

  The button layout is made for landscape (rotation 1 or 3, 480 x 320).

  Wiring
  - display SDO/MISO must be wired to the Teensy MISO (pin 12) for hardware read-back,
    or turn on the frame buffer below
  - TFT_DC must be a plain GPIO (on Teensy 4.x not 10, 36 or 37)
  - FT6336U on I2C (Wire: SDA 18, SCL 19 on a Teensy 4.0), plus RST and INT
*/

#include <ST7735_t3.h>
#include <ST7796_t3.h>
#include <ST77xx_t3_PrintScreen_SdFat.h>
#include <FT6336U.h>

#define TFT_CS   4
#define TFT_DC   5
#define TFT_RST  6
#define SD_CS    7
#define TFT_BL   255      // backlight (LED/BL) pin, 255 = not driven (wired to 3.3 V)
                          // must not be the same pin as TOUCH_INT or TOUCH_RST

// chip selects of any other SPI devices on the bus (here the ILI9341 and its
// XPT2046 touch from the ST7796vsILI9341 bench). They are driven HIGH so they
// stay off the bus. Remove the ones you don't have.
// Note: a device that does not release MISO when deselected (many ILI9341
// modules) still breaks the capture and the SD card. Disconnect its MISO, or
// use the frame buffer below (see "MISO tri-state issue" in the README)
const uint8_t otherSpiCS[] = { 10, 14 };

#define TOUCH_RST     2   // CTP_RST
#define TOUCH_INT     3   // CTP_INT
#define TOUCH_USE_INT 1   // 1 = only read the FT6336U when INT is low (faster),
                          // 0 = poll it over I2C every loop (use if INT is not wired)

// the FT6336U reports in the panel's native portrait orientation (rotation 0).
// readTouch() turns that into screen coordinates for DRAW_ROTATION.
// if drawing still does not follow your finger, use these fixes
#define TOUCH_SWAP_XY 0
#define TOUCH_FLIP_X  0
#define TOUCH_FLIP_Y  0

// a touch that lands further than this from the previous one (in pixels) is
// treated as a bad reading and skipped, so it can't pull a line across the screen
#define MAX_JUMP      60

#define DRAW_ROTATION 3           // 1 or 3 = landscape (480 x 320), 0 or 2 = portrait
#define NATIVE_W      320
#define NATIVE_H      480

// captures are saved as Image_000.BMP ... Image_999.BMP
#define FILE_FORMAT   "Image_%03d.BMP"
#define MAX_FILES     1000

// top bar: color boxes, then the buttons. Painting happens below it
#define BAR_H     40
#define BOX_W     36
#define PENRADIUS 3

#define BTN_H       (BAR_H - 6)
#define BTN_Y       3
#define BTN_GAP     4
#define CAPTURE_W   108           // fits a file name like "Image_003" (9 characters)
#define CLEAR_W     72
#define ARROW_W     34
#define CAPTURE_X   (Display.width() - CAPTURE_W - 3)
#define CLEAR_X     (CAPTURE_X - BTN_GAP - CLEAR_W)
#define NEXT_X      (CLEAR_X - BTN_GAP - ARROW_W)
#define PREV_X      (NEXT_X - BTN_GAP - ARROW_W)

ST7796_t3 Display = ST7796_t3(TFT_CS, TFT_DC, TFT_RST);
FT6336U ts(TOUCH_RST, TOUCH_INT);

const uint16_t colors[] = { ST7735_RED, ST7735_YELLOW, ST7735_GREEN,
                            ST7735_CYAN, ST7735_BLUE, ST7735_MAGENTA };
const uint8_t numColors = sizeof(colors) / sizeof(colors[0]);

uint8_t currentColor = 0;
int shownIndex = -1;              // saved file last loaded or captured, -1 = none
int nextIndex = 0;                // files 000 .. nextIndex-1 exist

bool penDown = false;
int lastX, lastY;
uint8_t jumpCount = 0;

void setup() {

  Serial.begin(115200);
  while (!Serial && millis() < 3000) {}
  Serial.println("Touch Paint + Capture");

  // keep every other SPI device deselected before the bus is used
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  for (uint8_t i = 0; i < sizeof(otherSpiCS); i++) {
    pinMode(otherSpiCS[i], OUTPUT);
    digitalWrite(otherSpiCS[i], HIGH);
  }

  if (TFT_BL != 255) {
    pinMode(TFT_BL, OUTPUT);
    digitalWrite(TFT_BL, HIGH);
  }

  Display.init(NATIVE_W, NATIVE_H);
  Display.setRotation(DRAW_ROTATION);

  // optional: with a frame buffer the capture reads RAM instead of the display
  // (needs 300 KB of RAM; then call Display.updateScreen() after drawing)
  // Display.useFrameBuffer(true);

  ts.begin();                        // resets the FT6336U (takes ~0.5 s)
  ts.write_g_mode(pollingMode);      // INT stays low for as long as a finger is down
  pinMode(TOUCH_INT, INPUT_PULLUP);
  delay(500);

  nextIndex = firstFreeIndex();
  if (nextIndex < 0) {
    Serial.println("SD card not found (or full), captures will fail");
    nextIndex = 0;
  }
  else {
    Serial.printf("%d saved file(s) on the SD card\n", nextIndex);
  }

  clearScreen();
}

void loop() {

  int x, y;

  if (!readTouch(x, y)) {
    penDown = false;
    return;
  }

  // ---- top bar: buttons and color boxes ----
  if (y < BAR_H) {
    penDown = false;
    if (inButton(x, y, CAPTURE_X, CAPTURE_W)) {
      captureScreen();
      waitForRelease();
    }
    else if (inButton(x, y, CLEAR_X, CLEAR_W)) {
      clearScreen();
      waitForRelease();
    }
    else if (inButton(x, y, PREV_X, ARROW_W)) {
      stepImage(-1);
      waitForRelease();
    }
    else if (inButton(x, y, NEXT_X, ARROW_W)) {
      stepImage(1);
      waitForRelease();
    }
    else {
      selectColor(x);
    }
    return;
  }

  // ---- painting ----
  if ((y - PENRADIUS) <= BAR_H || (y + PENRADIUS) >= Display.height()) {
    penDown = false;
    return;
  }

  if (penDown) {
    if (x == lastX && y == lastY) {
      return;
    }
    // a big jump within one stroke is a bad reading: skip it. If the touch keeps
    // reporting the new place, it is real, so start a new stroke there
    if (abs(x - lastX) > MAX_JUMP || abs(y - lastY) > MAX_JUMP) {
      if (++jumpCount < 3) {
        return;
      }
      penDown = false;
    }
  }

  if (penDown) {
    drawThickLine(lastX, lastY, x, y, colors[currentColor]);
  }
  else {
    Display.fillCircle(x, y, PENRADIUS, colors[currentColor]);
  }
  lastX = x;
  lastY = y;
  penDown = true;
  jumpCount = 0;

  Display.updateScreen();   // does nothing unless the frame buffer is on
}

// blank black screen with the top bar
void clearScreen() {
  shownIndex = -1;
  Display.fillScreen(ST7735_BLACK);
  drawTopBar();
  Display.updateScreen();
}

// color boxes and buttons. Drawn over a loaded file too, so the bar always
// shows the current color and the buttons work the same everywhere
void drawTopBar() {
  Display.fillRect(0, 0, Display.width(), BAR_H, ST7735_BLACK);
  for (uint8_t i = 0; i < numColors; i++) {
    Display.fillRect(BOX_W * i, 0, BOX_W, BAR_H, colors[i]);
  }
  Display.drawRect(BOX_W * currentColor, 0, BOX_W, BAR_H, ST7735_WHITE);
  drawButton(PREV_X, ARROW_W, "<");
  drawButton(NEXT_X, ARROW_W, ">");
  drawButton(CLEAR_X, CLEAR_W, "Clear");
  drawButton(CAPTURE_X, CAPTURE_W, "Capture");
}

// save the screen to the next free file, then draw it back from the card
void captureScreen() {

  char name[16];
  int index = firstFreeIndex();     // checked again in case the card was changed
  if (index < 0) {
    Serial.println("Capture FAILED: no SD card, or all file names are used");
    flashCapture("SD error");
    return;
  }
  fileName(index, name);

  Serial.printf("Saving %s...", name);
  if (!SaveBMP24(&Display, TFT_CS, TFT_DC, SD_CS, name)) {
    Serial.println("save FAILED.");
    flashCapture("SD error");
    return;
  }
  Serial.println("file saved.");

  nextIndex = index + 1;
  loadImage(index);
}

// load the previous (-1) or next (+1) saved file
void stepImage(int dir) {
  if (nextIndex == 0) {
    flashCapture("No files");
    return;
  }
  int index;
  if (shownIndex < 0) {
    index = (dir < 0) ? nextIndex - 1 : 0;      // first press: newest or oldest
  }
  else {
    index = ((shownIndex + dir) % nextIndex + nextIndex) % nextIndex;
  }
  loadImage(index);
}

// draw a saved file onto the screen, ready to paint on
void loadImage(int index) {

  char name[16];
  fileName(index, name);
  shownIndex = index;
  penDown = false;

  Display.fillScreen(ST7735_BLACK);
  Display.updateScreen();

  Serial.printf("Drawing %s...", name);
  bool ok = DrawBMP24(&Display, SD_CS, name);
  Serial.println(ok ? "drawing complete." : "draw FAILED.");

  drawTopBar();
  Display.updateScreen();
  char *dot = strchr(name, '.');    // "Image_003.BMP" -> "Image_003"
  if (dot) *dot = '\0';
  flashCapture(ok ? name : "Bad file");
}

void fileName(int index, char *name) {
  sprintf(name, FILE_FORMAT, index);
}

// first file number not on the card yet, or -1 if the card can't be read or is full
int firstFreeIndex() {
  SdFat sd;
  char name[16];
  int found = -1;
  if (sd.begin(SD_CS, SD_SCK_MHZ(20))) {
    for (int i = 0; i < MAX_FILES; i++) {
      fileName(i, name);
      if (!sd.exists(name)) {
        found = i;
        break;
      }
    }
  }
  // no sd.end() here: on Teensy it calls SPI.end(), which also stops the display
  return found;
}

void drawButton(int16_t x, int16_t w, const char *label) {
  // default font at size 2 is 12 x 16 pixels per character
  int16_t tw = strlen(label) * 12;
  Display.fillRoundRect(x, BTN_Y, w, BTN_H, 6, ST7735_BLACK);
  Display.drawRoundRect(x, BTN_Y, w, BTN_H, 6, ST7735_WHITE);
  Display.setTextSize(2);
  Display.setTextColor(ST7735_WHITE);
  Display.setCursor(x + (w - tw) / 2, BTN_Y + (BTN_H - 16) / 2);
  Display.print(label);
}

// show a short message on the Capture button, then put the button back
void flashCapture(const char *msg) {
  drawButton(CAPTURE_X, CAPTURE_W, msg);
  Display.updateScreen();
  delay(1200);
  drawButton(CAPTURE_X, CAPTURE_W, "Capture");
  Display.updateScreen();
}

bool inButton(int x, int y, int16_t bx, int16_t bw) {
  return (x >= bx) && (x < bx + bw) && (y >= BTN_Y) && (y < BTN_Y + BTN_H);
}

void selectColor(int x) {
  uint8_t c = x / BOX_W;
  if (c >= numColors || c == currentColor) {
    return;
  }
  // restore the old box, outline the new one
  Display.fillRect(BOX_W * currentColor, 0, BOX_W, BAR_H, colors[currentColor]);
  currentColor = c;
  Display.drawRect(BOX_W * currentColor, 0, BOX_W, BAR_H, ST7735_WHITE);
  Display.updateScreen();
}

// join the points with a line the pen's width
void drawThickLine(int x0, int y0, int x1, int y1, uint16_t color) {
  int dx = x1 - x0;
  int dy = y1 - y0;
  int steps = max(abs(dx), abs(dy)) / PENRADIUS;
  if (steps == 0) {
    steps = 1;
  }
  for (int i = 1; i <= steps; i++) {
    Display.fillCircle(x0 + dx * i / steps, y0 + dy * i / steps, PENRADIUS, color);
  }
}

void waitForRelease() {
  int x, y;
  while (readTouch(x, y)) {
    delay(20);
  }
}

// reads n consecutive FT6336U registers in one I2C transfer. Like the FT6336U
// reads the FT6336U and returns screen coordinates for DRAW_ROTATION.
// Note: the library reads each coordinate a byte at a time (with a 10 ms wait per
// byte), so while the finger moves the two bytes can come from different scans
// and the point jumps by 256 pixels. The MAX_JUMP check in loop() skips those
bool readTouch(int &x, int &y) {
#if TOUCH_USE_INT
  if (digitalRead(TOUCH_INT) == HIGH) return false;   // no finger down
#endif
  if (ts.read_touch_number() == 0) return false;
  int rx = ts.read_touch1_x();
  int ry = ts.read_touch1_y();
  if (rx >= NATIVE_W || ry >= NATIVE_H) return false;

  switch (DRAW_ROTATION & 3) {
    case 0: x = rx;                y = ry;                break;
    case 1: x = ry;                y = NATIVE_W - 1 - rx; break;
    case 2: x = NATIVE_W - 1 - rx; y = NATIVE_H - 1 - ry; break;
    case 3: x = NATIVE_H - 1 - ry; y = rx;                break;
  }

#if TOUCH_SWAP_XY
  int t = x; x = y; y = t;
#endif
#if TOUCH_FLIP_X
  x = Display.width() - 1 - x;
#endif
#if TOUCH_FLIP_Y
  y = Display.height() - 1 - y;
#endif
  return true;
}
