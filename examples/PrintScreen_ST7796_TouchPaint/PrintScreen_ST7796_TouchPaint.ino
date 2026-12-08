/*
  Touch paint + screen capture for an ST7796 (320 x 480) with an FT6336U
  capacitive touch controller, on a Teensy.

  Paint code adapted from the Adafruit_ILI9341 "touchpaint" example
  (Limor Fried / Ladyada for Adafruit Industries, MIT license).

  1. The screen starts black, with a row of color boxes and a "Capture" button
  2. Drag a finger on the screen to draw lines, tap a color box to change color
  3. Press "Capture": the screen is saved to the next free file on the SD card
     (PAINT000.BMP, PAINT001.BMP, ...), then the saved file is drawn back so you
     see what was captured. The buttons change to "<", ">" and "Clear"
  4. "<" and ">" step through the saved files (wrapping around)
  5. Press "Clear": back to step 1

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
#include <Wire.h>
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

// captures are saved as PAINT000.BMP ... PAINT999.BMP
#define FILE_FORMAT   "PAINT%03d.BMP"
#define MAX_FILES     1000

// size of the color selection boxes and the paintbrush
#define BOXSIZE   40
#define PENRADIUS 3

// buttons along the top right: [ < ] [ > ] [ Capture / Clear ]
#define BTN_H     (BOXSIZE - 6)
#define BTN_Y     3
#define BTN_GAP   6
#define MAIN_W    120
#define ARROW_W   50
#define MAIN_X    (Display.width() - MAIN_W - 3)
#define NEXT_X    (MAIN_X - BTN_GAP - ARROW_W)
#define PREV_X    (NEXT_X - BTN_GAP - ARROW_W)

ST7796_t3 Display = ST7796_t3(TFT_CS, TFT_DC, TFT_RST);
FT6336U ts(TOUCH_RST, TOUCH_INT);

const uint16_t colors[] = { ST7735_RED, ST7735_YELLOW, ST7735_GREEN,
                            ST7735_CYAN, ST7735_BLUE, ST7735_MAGENTA };
const uint8_t numColors = sizeof(colors) / sizeof(colors[0]);

uint8_t currentColor = 0;
bool viewing = false;             // false = painting, buttons: Capture
                                  // true  = showing a saved file, buttons: < > Clear
int viewIndex = 0;                // file being shown
int nextIndex = 0;                // files PAINT000 .. nextIndex-1 exist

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

  drawPaintScreen();
}

void loop() {

  int x, y;

  if (!readTouch(x, y)) {
    penDown = false;
    return;
  }

  // ---- buttons ----
  if (inRect(x, y, MAIN_X, MAIN_W)) {
    penDown = false;
    if (viewing) {
      drawPaintScreen();
    }
    else {
      captureScreen();
    }
    waitForRelease();
    return;
  }

  if (viewing) {
    if (inRect(x, y, PREV_X, ARROW_W)) {
      showImage(stepIndex(viewIndex, -1));
      waitForRelease();
    }
    else if (inRect(x, y, NEXT_X, ARROW_W)) {
      showImage(stepIndex(viewIndex, 1));
      waitForRelease();
    }
    return;               // no painting on a saved image
  }

  // ---- painting ----
  if (y < BOXSIZE) {
    selectColor(x);
    penDown = false;
    return;
  }

  if (!inCanvas(y)) {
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

// step 1: black screen, color boxes, Capture button
void drawPaintScreen() {
  viewing = false;
  penDown = false;
  Display.fillScreen(ST7735_BLACK);
  for (uint8_t i = 0; i < numColors; i++) {
    Display.fillRect(BOXSIZE * i, 0, BOXSIZE, BOXSIZE, colors[i]);
  }
  Display.drawRect(BOXSIZE * currentColor, 0, BOXSIZE, BOXSIZE, ST7735_WHITE);
  drawButton(MAIN_X, MAIN_W, "Capture");
  Display.updateScreen();
}

// step 3: save the screen to the next free file, then show it
void captureScreen() {

  char name[16];
  int index = firstFreeIndex();     // checked again in case the card was changed
  if (index < 0) {
    Serial.println("Capture FAILED: no SD card, or all file names are used");
    flashButton("SD error");
    return;
  }
  fileName(index, name);

  Serial.printf("Saving %s...", name);
  if (!SaveBMP24(&Display, TFT_CS, TFT_DC, SD_CS, name)) {
    Serial.println("save FAILED.");
    flashButton("SD error");
    return;
  }
  Serial.println("file saved.");

  nextIndex = index + 1;
  showImage(index);
}

// draw a saved file, with the < > Clear buttons and the file name on top
void showImage(int index) {

  char name[16];
  fileName(index, name);
  viewing = true;
  viewIndex = index;

  Display.fillScreen(ST7735_BLACK);
  Display.updateScreen();

  Serial.printf("Drawing %s...", name);
  bool ok = DrawBMP24(&Display, SD_CS, name);
  Serial.println(ok ? "drawing complete." : "draw FAILED.");

  drawButton(PREV_X, ARROW_W, "<");
  drawButton(NEXT_X, ARROW_W, ">");
  drawButton(MAIN_X, MAIN_W, "Clear");

  Display.setTextSize(2);
  Display.setTextColor(ST7735_WHITE, ST7735_BLACK);
  Display.setCursor(4, Display.height() - 20);
  Display.print(name);
  if (!ok) {
    Display.print("  can't read file");
  }
  Display.updateScreen();
}

// next saved file before (-1) or after (+1) this one, wrapping around
int stepIndex(int index, int dir) {
  if (nextIndex <= 0) {
    return index;
  }
  return ((index + dir) % nextIndex + nextIndex) % nextIndex;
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
  sd.end();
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
void flashButton(const char *msg) {
  drawButton(MAIN_X, MAIN_W, msg);
  Display.updateScreen();
  delay(1500);
  drawButton(MAIN_X, MAIN_W, "Capture");
  Display.updateScreen();
}

bool inRect(int x, int y, int16_t bx, int16_t bw) {
  return (x >= bx) && (x < bx + bw) && (y >= BTN_Y) && (y < BTN_Y + BTN_H);
}

bool inCanvas(int y) {
  return ((y - PENRADIUS) > BOXSIZE) && ((y + PENRADIUS) < Display.height());
}

void selectColor(int x) {
  uint8_t c = x / BOXSIZE;
  if (c >= numColors || c == currentColor) {
    return;
  }
  // restore the old box, outline the new one
  Display.fillRect(BOXSIZE * currentColor, 0, BOXSIZE, BOXSIZE, colors[currentColor]);
  currentColor = c;
  Display.drawRect(BOXSIZE * currentColor, 0, BOXSIZE, BOXSIZE, ST7735_WHITE);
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

// reads the FT6336U and returns screen coordinates for DRAW_ROTATION.
// The touch count and the X and Y registers (0x02 - 0x06) are read in one I2C
// transfer, so X and Y always come from the same scan. Reading them one byte at
// a time (as the FT6336U library does, with a 10 ms wait per byte) can mix bytes
// from two scans while the finger moves, which makes a point jump by 256 pixels
bool readTouch(int &x, int &y) {
#if TOUCH_USE_INT
  if (digitalRead(TOUCH_INT) == HIGH) return false;   // no finger down
#endif
  uint8_t r[5];
  Wire.beginTransmission(I2C_ADDR_FT6336U);
  Wire.write(FT6336U_ADDR_TD_STATUS);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(I2C_ADDR_FT6336U, 5) != 5) return false;
  for (uint8_t i = 0; i < 5; i++) {
    r[i] = Wire.read();
  }

  uint8_t touches = r[0] & 0x0F;
  if (touches == 0 || touches > 2) return false;

  // event flag: 0 = press down, 1 = lift up, 2 = contact, 3 = no event.
  // a lift-up sample can carry a stale position, so only use down and contact
  uint8_t event = r[1] >> 6;
  if (event == 1 || event == 3) return false;

  int rx = ((r[1] & 0x0F) << 8) | r[2];
  int ry = ((r[3] & 0x0F) << 8) | r[4];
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
