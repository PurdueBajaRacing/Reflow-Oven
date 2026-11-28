/**
 * Reflow Oven Controller
 * ----------------------
 * Controls a solid-state relay (SSR) based on a thermal profile interpolation schedule.
 * Visualizes current temperature vs. target profile on an ILI9341 TFT display using a MAX6675 thermocouple.
 */

#include "Adafruit_GFX.h"
#include "Adafruit_ILI9341.h"
#include "InterpolationLib.h"
#include "MAX6675.h"
#include <Arduino.h>
#include <SPI.h>

// ==========================================
// CONFIGURATION & CONSTANTS
// ==========================================

#define DEBUG false
#define CALIBRATE_SECONDS 10  // Lookahead window in seconds for heating prediction
#define CALIBRATE_TEMP 10     // Estimated temperature overshoot offset over calibration window
#define PREHEAT_TEMP 80       // Target temperature during initial manual preheat phase (°C)
#define SWITCH_DELAY 1000     // Minimum delay (ms) between solid-state relay toggles to prevent chatter

// Hardware Pin Definitions
#define THERMO_DAT 26
#define THERMO_CLK 27
#define THERMO_CS 28

#define TFT_DC 22
#define TFT_CS 21
#define TFT_MOSI 3
#define TFT_SCK 2
#define TFT_RST 5
#define TFT_MISO 0

#define RELAYPIN 8
#define STARTBTN 4
#define PREHEATBTN 7
#define BUZZERPIN 6

// Display Dimensions & UI Layout Constants
#define SCREEN_WIDTH 320
#define SCREEN_HEIGHT 240
#define TEXT_HEIGHT 24
#define DIVIDER_LINE_THICKNESS 3

// ==========================================
// REFLOW PROFILE DATA
// ==========================================

// Active Thermal Profile Settings (Datasheet Standard)
const float timerange[] = {0.0, 280.0};              // [min_time, max_time] in seconds
const float temprange[] = {25.0, 235.0};             // [min_temp, max_temp] in °C
double times[] = {0, 30, 120, 150, 210, 240, 280};   // Profile keyframe timestamps (non-const for interpolation lib)
double temps[] = {25, 100, 150, 183, 235, 183, 25};  // Profile keyframe temperatures (non-const for interpolation lib)
const float maxTemperature[] = {210.0, 235.0};       // [timestamp_at_peak, peak_temperature]

// ==========================================
// DERIVED DISPLAY CONSTANTS & HARDWARE INSTANCES
// ==========================================

// Baseline Y-pixel position for the 0°C line (accounting for lower status text bar)
const int zeroY = SCREEN_HEIGHT - TEXT_HEIGHT - 2 - DIVIDER_LINE_THICKNESS;
const int arrayLen = sizeof(temps) / sizeof(temps[0]);

// Pixels per Second (X-axis) and Pixels per Degree (Y-axis) conversion scale factors
const float PpSX = SCREEN_WIDTH / (timerange[1] - timerange[0]);
const float PpDY = zeroY / (temprange[1] - temprange[0]);
const float secondsPerPixel = 1.0f / PpSX;

// Peripheral Objects
Adafruit_ILI9341 tft = Adafruit_ILI9341(TFT_CS, TFT_DC, TFT_MOSI, TFT_SCK, TFT_RST, TFT_MISO);
MAX6675 thermoCouple(THERMO_CS, THERMO_DAT, THERMO_CLK);

// ==========================================
// SYSTEM STATE VARIABLES
// ==========================================

float temperature = 0.0f;
unsigned long int lastSwitch = 0;  // Timestamp of last relay state toggle (ms)
unsigned long int startTime = 0;   // Timestamp when active reflow process started (ms)
int currentStage = 1;              // Current index in keyframe profile
bool stageDone = false;            // Flag indicating target stage temperature was reached

// Forward Function Declarations
void finishedReflow();
float getTargetTemp(int futureTime = 0);
bool setRelay(bool holdTemp = false, int tempToHold = 0);

// ==========================================
// SETUP & INITIALIZATION
// ==========================================

void setup() {
  // 1. Configure Hardware GPIOs (Safety: Ensure relay defaults to OFF)
  pinMode(RELAYPIN, OUTPUT);
  digitalWrite(RELAYPIN, LOW);
  pinMode(STARTBTN, INPUT_PULLUP);
  pinMode(PREHEATBTN, INPUT_PULLUP);
  pinMode(BUZZERPIN, OUTPUT);

  Serial.begin(115200);

  // 2. Initialize Displays & SPI Peripherals
  SPI.begin();
  thermoCouple.begin();
  tft.begin();
  tft.setRotation(1);
  tft.cp437(true);
  tft.setTextColor(0xFFFF, 0x0000);
  tft.fillScreen(ILI9341_BLACK);

  // 3. Verify Thermocouple Hardware Connection
  Serial.println(__FILE__);
  Serial.print("MAX6675_LIB_VERSION: ");
  Serial.println(MAX6675_LIB_VERSION);

  thermoCouple.setSPIspeed(4000000);
  thermoCouple.setOffset(0);
  int status = thermoCouple.read();
  if (status != 0) {
    Serial.println(status);
    tft.print("Thermocouple Error!");
    while (1) {
      delay(25);  // Halt execution if sensor failure detected
    }
  }
  temperature = thermoCouple.getCelsius();
  Serial.println(temperature);

  // 4. Render Thermal Profile Reference Grid lines on Screen
  int mappedTime;
  int mappedTemp;
  for (int i = 1; i < arrayLen - 1; i++) {
    mappedTime = (times[i] - timerange[0]) * PpSX;
    mappedTemp = zeroY - (temps[i] - temprange[0]) * PpDY;

    // Draw horizontal stage reference lines
    if (times[i] > maxTemperature[0]) {
      for (int j = SCREEN_WIDTH; j * 3 > mappedTime; j--) {
        tft.drawPixel(j * 3, mappedTemp, ILI9341_PURPLE);
      }
    } else if (times[i] < maxTemperature[0]) {
      for (int j = 0; j * 3 < mappedTime; j++) {
        tft.drawPixel(j * 3, mappedTemp, ILI9341_PURPLE);
      }
    }

    // Draw vertical stage timestamp reference lines
    for (int k = (SCREEN_HEIGHT - TEXT_HEIGHT); k * 3 > mappedTemp; k--) {
      tft.drawPixel(mappedTime, k * 3, ILI9341_PURPLE);
    }
  }

  // Clear lower text banner background
  tft.fillRect(0, SCREEN_HEIGHT - TEXT_HEIGHT, SCREEN_WIDTH, SCREEN_HEIGHT, ILI9341_BLACK);

  // 5. Draw Target Spline Thermal Curve
  int interpolatedPoint;
  for (int i = 0; i < SCREEN_WIDTH; i++) {
    interpolatedPoint = Interpolation::ConstrainedSpline(times, temps, arrayLen, secondsPerPixel * i);
    tft.drawPixel(i, zeroY - (interpolatedPoint - temprange[0]) * PpDY, ILI9341_YELLOW);
  }

  // 6. Draw Divider Line & UI Header Formatting
  for (int i = 0; i < DIVIDER_LINE_THICKNESS; i++) {
    tft.drawFastHLine(0, SCREEN_HEIGHT - TEXT_HEIGHT - i - 2, SCREEN_WIDTH, ILI9341_WHITE);
  }
  tft.setTextSize(TEXT_HEIGHT / 8);

  // 7. Idle Loop: Display animated waiting status until user presses a button
  int j = 0;
  unsigned long int lastDot = millis() - 1000;
  while (digitalRead(STARTBTN) && digitalRead(PREHEATBTN)) {
    if (millis() > lastDot + 1000) {
      tft.setCursor(0, SCREEN_HEIGHT - TEXT_HEIGHT);
      switch (j % 4) {
      case 0:
        tft.print("Ready.   ");
        break;
      case 1:
        tft.print("Ready..");
        break;
      case 2:
        tft.print("Ready...");
        break;
      case 3:
        tft.print("Ready....");
        break;
      }
      j++;
      lastDot = millis();
    }
  }

  // 8. Preheat Phase: Held while START button is not yet triggered
  while (digitalRead(STARTBTN)) {
    thermoCouple.read();
    temperature = thermoCouple.getCelsius();
    tft.setCursor(0, SCREEN_HEIGHT - TEXT_HEIGHT);

    // Color code status text: RED when heating, BLUE when cooling/holding
    bool heating = setRelay(true, PREHEAT_TEMP);
    tft.setTextColor(heating ? ILI9341_RED : ILI9341_BLUE, 0x000000);
    tft.print("Preheat: ");
    tft.setTextColor(ILI9341_WHITE, 0x000000);
    tft.print(temperature);
  }

  // Prepare UI for active run
  tft.fillRect(0, SCREEN_HEIGHT - TEXT_HEIGHT, SCREEN_WIDTH, TEXT_HEIGHT, ILI9341_BLACK);
  tft.setCursor(0, SCREEN_HEIGHT - TEXT_HEIGHT);

  startTime = millis();  // Lock timestamp for profile timer start
}

// ==========================================
// MAIN CONTROL LOOP
// ==========================================

void loop() {
  // Read temperature sensor
  thermoCouple.read();
  temperature = thermoCouple.getCelsius();

  // Evaluate stage transition logic
  if (temperature > getTargetTemp()) {
    stageDone = true;
  }

  // Progress stage when elapsed time exceeds stage duration and threshold was met
  unsigned long elapsedTimeSec = (millis() - startTime) / 1000;
  if (stageDone && elapsedTimeSec > times[currentStage]) {
    stageDone = false;
    currentStage++;

    // Check for complete process completion
    if (currentStage >= arrayLen - 1 && elapsedTimeSec >= timerange[1]) {
      finishedReflow();
    }
  }

  // Render telemetry to screen (Current Temp / Target Temp °C)
  tft.setCursor(5 * 0.6 * TEXT_HEIGHT, SCREEN_HEIGHT - TEXT_HEIGHT);
  tft.print(temperature);
  tft.print("/");
  tft.print((int) getTargetTemp());
  tft.write(0xF8);  // Degree symbol in Extended ASCII
  tft.print("C  ");

  // Compute thermal relay state
  bool isSwitchOn = setRelay(false);

  // Plot real-time temperature graph on display
  tft.setCursor(0, SCREEN_HEIGHT - TEXT_HEIGHT);
  tft.print(elapsedTimeSec);
  tft.drawPixel(elapsedTimeSec * PpSX, zeroY - (temperature - temprange[0]) * PpDY, isSwitchOn ? ILI9341_RED : ILI9341_BLUE);

// Optional serial logging
#if (DEBUG)
  Serial.print(elapsedTimeSec);
  Serial.print("\tTemperature: ");
  Serial.print(temperature);
  Serial.print("\tTarget: ");
  Serial.print(getTargetTemp());
  Serial.print("\tStage: ");
  Serial.print(currentStage);
  Serial.print("\tRelay: ");
  Serial.println(isSwitchOn);
#endif
}

// ==========================================
// HELPER FUNCTIONS
// ==========================================

/**
 * Handles end of reflow cycle.
 * De-energizes heating element and draws final cooling temperature curve.
 */
void finishedReflow() {
  digitalWrite(RELAYPIN, LOW);  // Safe shutdown

  tft.fillRect(0, SCREEN_HEIGHT - TEXT_HEIGHT, SCREEN_WIDTH, TEXT_HEIGHT, ILI9341_BLACK);
  tft.setCursor(0, SCREEN_HEIGHT - TEXT_HEIGHT);
  tft.print("Done! ");
  tft.print((millis() - startTime) / 1000);
  tft.print("s");

  // Infinite loop: continue updating screen graph during cooling phase
  while (1) {
    thermoCouple.read();
    temperature = thermoCouple.getCelsius();
    unsigned long sec = (millis() - startTime) / 1000;

    tft.drawPixel(sec * PpSX, zeroY - (temperature - temprange[0]) * PpDY, ILI9341_BLUE);
    delay(1.0 / PpSX * 500);  // Log point every half horizontal pixel step
  }
}

/**
 * Calculates current profile target temperature based on elapsed time.
 * @param futureTime Lookahead offset in seconds.
 * @return Target temperature (°C).
 */
float getTargetTemp(int futureTime) {
  int checkTime = (millis() - startTime) / 1000 + futureTime;

  if (checkTime > times[currentStage]) {
    return temps[currentStage + 1];
  } else {
    return temps[currentStage];
  }
}

/**
 * Control algorithm for thermal switching.
 * Incorporates simple predictive estimation to prevent thermal lag undershoot/overshoot.
 * 
 * @param holdTemp Override flag to hold a static temperature instead of following schedule.
 * @param tempToHold Static temperature value (°C) to hold if holdTemp is true.
 * @return Current output state of the relay (true = energized/heating).
 */
bool setRelay(bool holdTemp, int tempToHold) {
  int switchState = digitalRead(RELAYPIN);
  bool isHeatNeeded = false;
  int targetTemp;

  // Evaluates lookahead trajectory across CALIBRATE_SECONDS window
  for (int i = 0; i < CALIBRATE_SECONDS; i += 5) {
    targetTemp = holdTemp ? tempToHold : getTargetTemp(i);

    // Linear temperature prediction model based on offset
    float predictedTemp = temperature + (CALIBRATE_TEMP * i / CALIBRATE_SECONDS);

    if (predictedTemp < targetTemp) {
      isHeatNeeded = true;
      break;
    }
  }

  // Apply state change if hysteresis timing threshold (SWITCH_DELAY) has elapsed
  if (isHeatNeeded && !switchState && millis() > lastSwitch + SWITCH_DELAY) {
    digitalWrite(RELAYPIN, HIGH);
    switchState = 1;
    lastSwitch = millis();
  } else if (!isHeatNeeded && switchState && millis() > lastSwitch + SWITCH_DELAY) {
    digitalWrite(RELAYPIN, LOW);
    switchState = 0;
    lastSwitch = millis();
  }

  return switchState;
}