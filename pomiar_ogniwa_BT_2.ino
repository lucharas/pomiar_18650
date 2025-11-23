#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_INA219.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// ======== SPIFFS + BT ========
#include <FS.h>
#include <SPIFFS.h>
#include "BluetoothSerial.h"
BluetoothSerial SerialBT;

const char* LOG_PATH = "/log.csv";
const uint32_t LOG_INTERVAL_MS = 10000;  // zapis co 10 s
unsigned long lastLogMs = 0;
bool btReady = false;            // <-- zmiana nazwy (by nie kolidować z btStarted())
bool logSentAfterFinish = false;

// ================== Piny ==================
const int PIN_BTN1   = 32;  // B1
const int PIN_BTN2   = 33;  // B2
const int PIN_DALLAS = 26;  // DS18B20
const int PIN_LOAD   = 27;  // TIP120 sterowanie
const int PIN_LED_G  = 4;   // zielona dioda (done)
const int PIN_LED_B  = 2;   // niebieska dioda (testing)

const int PIN_SDA    = 21;  // I2C SDA (OLED + INA219)
const int PIN_SCL    = 22;  // I2C SCL

// ================== OLED ==================
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// ================== INA219 ==================
Adafruit_INA219 ina219;

// ================== Dallas ==================
OneWire oneWire(PIN_DALLAS);
DallasTemperature dallas(&oneWire);

// ================== Stany ==================
enum State {
  STATE_PREPARE = 0,
  STATE_TESTING,
  STATE_FINISHED
};

State state = STATE_PREPARE;

// ================== Pomiar / integracja ==================
float capacity_mAh      = 0.0f;   // zgromadzona pojemność
unsigned long startTestMs    = 0; // czas startu testu
unsigned long lastIntegMs    = 0; // czas ostatniej integracji
unsigned long lastSampleMs   = 0; // do próbkowania co 1 s
unsigned long testDuration_s = 0; // zapamiętany czas testu (do podsumowania)

// aktualne odczyty
float lastUbat_V = 0.0f;
float lastI_mA   = 0.0f;
float lastP_mW   = 0.0f;
float lastTemp_C = 0.0f;

// maksima z całego testu
float tempMax_C = -1000.0f;
float uMax_V    = 0.0f;
float iMax_A    = 0.0f;

// ================== Przyciski (edge) ==================
bool lastBtn1State = HIGH;
bool lastBtn2State = HIGH;

bool readButtonEdge(int pin, bool &lastState) {
  bool now = digitalRead(pin);
  bool pressed = (lastState == HIGH && now == LOW);
  lastState = now;
  return pressed;
}

// ================== Pomiar z Dallas ==================
float readDallasTempC() {
  dallas.requestTemperatures();
  float t = dallas.getTempCByIndex(0);
  return t;
}

// ================== Pomiar z INA219 ==================
void readIna219(float &ubat_V, float &i_mA, float &p_mW) {
  float shunt_mV = ina219.getShuntVoltage_mV();
  float bus_V    = ina219.getBusVoltage_V();
  float current  = ina219.getCurrent_mA();
  float power    = ina219.getPower_mW();

  ubat_V = bus_V + (shunt_mV / 1000.0f);
  i_mA   = current;
  p_mW   = power;
}

// ================== Formatowanie czasu t = hh:mm:ss ==================
void formatTime(unsigned long elapsed_s, char *buf, size_t len) {
  unsigned long h = elapsed_s / 3600;
  unsigned long m = (elapsed_s % 3600) / 60;
  unsigned long s = elapsed_s % 60;
  snprintf(buf, len, "%lu:%02lu:%02lu", h, m, s);
}

// ================== Rysowanie OLED ==================
void drawScreen(State st,
                float capacity_mAh,
                float tempC,
                float ubat_V,
                float current_A,
                unsigned long elapsed_s,
                float tMax_C,
                float uMax_V,
                float iMax_A)
{
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  if (st == STATE_FINISHED) {
    // ========= Widok podsumowania =========

    // linia 1: pojemność i Tmax (duża czcionka, bez opisów)
    display.setTextSize(2);

    // pojemność po lewej
    display.setCursor(0, 0);
    int q_int = (int)(capacity_mAh + 0.5f);
    display.print(q_int);

    // Tmax po prawej
    display.setCursor(80, 0);  // „na oko” po prawej
    if (tMax_C < -50 || tMax_C > 200) {
      display.print("---");
    } else {
      int t_int = (int)(tMax_C + 0.5f);
      display.print(t_int);
    }

    // linia 2: Um i Im (podpisane)
    display.setTextSize(1);
    display.setCursor(0, 20);
    display.print("Um=");
    display.print(uMax_V, 2);
    display.print("V");

    int16_t xI = SCREEN_WIDTH - (11 * 6); // miejsce na "Im=1.23A"
    display.setCursor(xI, 20);
    display.print("Im=");
    display.print(iMax_A, 2);
    display.print("A");

    // linia 3: czas testu (zamrożony)
    display.setCursor(0, 32);
    display.print("t = ");
    char tbuf[16];
    formatTime(elapsed_s, tbuf, sizeof(tbuf));
    display.print(tbuf);

    // linia 4: stan
    display.setCursor(0, 44);
    display.print("FINISH (s=snd,c=clr)");

    // linia 5: opisy przycisków
    display.setCursor(0, 56);
    display.print("B1:PREP  B2:-");

    display.display();
    return;
  }

  // ========= Widok PREPARE / TESTING =========

  // ---- linia 1: Q + T (czcionka 2) ----
  display.setTextSize(2);

  display.setCursor(0, 0);
  int q_int = (int)(capacity_mAh + 0.5f);
  display.print(q_int);
  int xAfter = display.getCursorX();
  display.setTextSize(1);
  display.setCursor(xAfter, 7);
  display.print("mAh");

  // temperatura po prawej, 3 cyfry + 'C'
  display.setTextSize(2);
  display.setCursor(90, 0);
  if (tempC < -50 || tempC > 200) {
    display.print("---");
  } else {
    int t_int = (int)(tempC + 0.5f);
    display.print(t_int);
  }
  display.setTextSize(1);
  display.setCursor(display.getCursorX(), 0);
  display.print("C");

  // ---- linia 2: U i I (czcionka 1) ----
  display.setTextSize(1);

  // U po lewej: "U=3.98 V"
  display.setCursor(0, 20);
  display.print("U=");
  display.print(ubat_V, 2);
  display.print(" V");

  // I po prawej: "I=1.98 A"
  int16_t xI2 = SCREEN_WIDTH - (10 * 6);
  display.setCursor(xI2, 20);
  display.print("I=");
  display.print(current_A, 2);
  display.print(" A");

  // ---- linia 3: czas ----
  display.setCursor(0, 32);
  display.print("t = ");
  char tbuf[16];
  formatTime(elapsed_s, tbuf, sizeof(tbuf));
  display.print(tbuf);

  // ---- linia 4: nazwa stanu ----
  display.setCursor(0, 44);
  if (st == STATE_PREPARE) {
    display.print("PREPARE");
  } else if (st == STATE_TESTING) {
    display.print("TESTING");
  }

  // ---- linia 5: opisy B1 / B2 ----
  display.setCursor(0, 56);
  if (st == STATE_PREPARE) {
    display.print("B1:TEST  B2:-");
  } else if (st == STATE_TESTING) {
    display.print("B1:-     B2:STOP");
  }

  display.display();
}

// ======== BT i logowanie bez buforowania ========
void ensureBT() {
  if (!btReady) {
    SerialBT.begin("LiIonTester");  // nazwa urządzenia
    btReady = true;
    Serial.println("BT started: LiIonTester");
  }
}

void logSampleAndSendBT(
  unsigned long czas_s,
  float capacity_mAh_val,
  float lastUbat_V_val,
  float lastI_mA_val,
  float lastTemp_C_val
) {
  float current_A = lastI_mA_val / 1000.0f;
  if (current_A < 0) current_A = 0;

  // zapis do pliku (open->write->close)
  File f = SPIFFS.open(LOG_PATH, FILE_APPEND);
  if (f) {
    f.printf("%lu,%.2f,%.2f,%.3f,%.1f\n",
             czas_s,
             capacity_mAh_val,
             lastUbat_V_val,
             current_A,
             lastTemp_C_val);
    f.close();
  }

  // równoległa wysyłka samych wartości po BT
  if (SerialBT.hasClient()) {
    SerialBT.printf("%lu,%.2f,%.2f,%.3f,%.1f\n",
                    czas_s,
                    capacity_mAh_val,
                    lastUbat_V_val,
                    current_A,
                    lastTemp_C_val);
  }
}

void sendWholeLogOverBT() {
  if (!SerialBT.hasClient()) return;

  File f = SPIFFS.open(LOG_PATH, FILE_READ);
  if (!f) {
    SerialBT.println("#LOG: no file");
    return;
  }
  SerialBT.println("#LOG: BEGIN");
  const size_t BUFSZ = 256;
  static char buf[BUFSZ + 1];
  while (f.available()) {
    size_t n = f.readBytesUntil('\n', buf, BUFSZ);
    buf[n] = '\0';
    SerialBT.println(buf);
  }
  f.close();
  SerialBT.println("#LOG: END");
}

void handleBTCommands() {
  while (SerialBT.available()) {
    char cmd = SerialBT.read();
    if (cmd == 'c') {
      if (SPIFFS.remove(LOG_PATH)) {
        SerialBT.println("#LOG: CLEARED");
      } else {
        SerialBT.println("#LOG: CLEAR_FAIL");
      }
    } else if (cmd == 's') {
      // opcjonalnie: ręczny zrzut logu
      sendWholeLogOverBT();
    }
  }
}

// ================== OLED helpery (deklaracje wcześniej użyte) ==================
void drawScreen(State st,
                float capacity_mAh,
                float tempC,
                float ubat_V,
                float current_A,
                unsigned long elapsed_s,
                float tMax_C,
                float uMax_V,
                float iMax_A);

// ================== SETUP ==================
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nLi-Ion Capacity Tester v2 (logs + BT)");

  // I2C
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(100000);  // 100kHz

  // OLED
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println("ERR: SSD1306 not found");
    while (1) {
      delay(1000);
    }
  }

  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("Li-Ion Tester v2");
  display.println("Init...");
  display.display();

  // INA219
  if (!ina219.begin()) {
    display.clearDisplay();
    display.setCursor(0, 0);
    display.println("No INA219!");
    display.display();
    Serial.println("ERR: INA219 not found");
    while (1) {
      delay(1000);
    }
  }
  ina219.setCalibration_32V_2A();

  // Dallas
  dallas.begin();

  // Piny
  pinMode(PIN_BTN1, INPUT_PULLUP);
  pinMode(PIN_BTN2, INPUT_PULLUP);
  pinMode(PIN_LOAD, OUTPUT);
  pinMode(PIN_LED_G, OUTPUT);
  pinMode(PIN_LED_B, OUTPUT);

  digitalWrite(PIN_LOAD, LOW);
  digitalWrite(PIN_LED_G, LOW);
  digitalWrite(PIN_LED_B, LOW);

  state           = STATE_PREPARE;
  capacity_mAh    = 0.0f;
  startTestMs     = 0;
  lastIntegMs     = millis();
  lastSampleMs    = 0;
  testDuration_s  = 0;

  tempMax_C = -1000.0f;
  uMax_V    = 0.0f;
  iMax_A    = 0.0f;

  // wstępny odczyt
  lastTemp_C = readDallasTempC();
  readIna219(lastUbat_V, lastI_mA, lastP_mW);

  // SPIFFS
  if (!SPIFFS.begin(true)) {
    Serial.println("ERR: SPIFFS mount failed!");
  } else {
    Serial.println("SPIFFS mounted");
  }

  // BT w PREPARE
  ensureBT();

  lastLogMs = millis();      // tak, by pierwsze logowanie było po ~10 s
  logSentAfterFinish = false;
}

// ================== LOOP ==================
void loop() {
  unsigned long now = millis();

  // przyciski
  bool b1Pressed = readButtonEdge(PIN_BTN1, lastBtn1State);
  bool b2Pressed = readButtonEdge(PIN_BTN2, lastBtn2State);

  // Pomiar co 1 sekunda
  bool doSample = false;
  if (now - lastSampleMs >= 1000) {
    lastSampleMs = now;
    doSample = true;

    lastTemp_C = readDallasTempC();
    readIna219(lastUbat_V, lastI_mA, lastP_mW);
  }

  // Komendy BT
  handleBTCommands();

  unsigned long elapsed_s = 0;

  // ================== LOGIKA STANÓW ==================
  switch (state) {
    case STATE_PREPARE: {
        ensureBT();

        // brak obciazenia
        digitalWrite(PIN_LOAD, LOW);
        digitalWrite(PIN_LED_B, LOW);
        digitalWrite(PIN_LED_G, LOW);

        capacity_mAh    = 0.0f;
        testDuration_s  = 0;
        elapsed_s       = 0;

        // B1 -> start testu
        if (b1Pressed) {
          // upewnij się, że teraz mierzymy napięcie NIEOBCIĄŻONEGO ogniwa
          digitalWrite(PIN_LOAD, LOW);
          delay(50); // króciutki czas na ustabilizowanie
          lastTemp_C = readDallasTempC();
          readIna219(lastUbat_V, lastI_mA, lastP_mW);

          capacity_mAh    = 0.0f;
          startTestMs     = now;
          lastIntegMs     = now;
          testDuration_s  = 0;
          lastLogMs       = now;
          logSentAfterFinish = false;

          // 0 s, Q=0, U_bez obciążenia, I ~ 0, T
          logSampleAndSendBT(
            0,
            capacity_mAh,
            lastUbat_V,
            lastI_mA,
            lastTemp_C
          );

          // reset maksimów na podstawie pierwszego pomiaru
          tempMax_C = lastTemp_C;
          uMax_V    = lastUbat_V;
          iMax_A    = (lastI_mA > 0) ? (lastI_mA / 1000.0f) : 0.0f;

          // teraz dopiero włączamy obciążenie
          digitalWrite(PIN_LOAD, HIGH); // ON
          digitalWrite(PIN_LED_B, HIGH);
          digitalWrite(PIN_LED_G, LOW);

          state = STATE_TESTING;
          Serial.println("STATE: TESTING");
        }


        break;
      }

    case STATE_TESTING: {
        digitalWrite(PIN_LOAD, HIGH);
        digitalWrite(PIN_LED_B, HIGH);
        digitalWrite(PIN_LED_G, LOW);

        // liczenie czasu testu
        if (startTestMs == 0) startTestMs = now;
        elapsed_s = (now - startTestMs) / 1000;

        // integracja mAh + aktualizacja maksimów
        if (doSample) {
          float dt_s = (now - lastIntegMs) / 1000.0f;
          lastIntegMs = now;

          float i_mA = lastI_mA;
          if (i_mA < 0) i_mA = 0;
          capacity_mAh += i_mA * (dt_s / 3600.0f);  // mA * h

          // maksymalne wartości
          if (lastTemp_C > tempMax_C) tempMax_C = lastTemp_C;
          if (lastUbat_V > uMax_V)    uMax_V    = lastUbat_V;

          float currA = i_mA / 1000.0f;
          if (currA > iMax_A) iMax_A = currA;
        }

        // zapis co 10 s + wysyłka po BT
        if (now - lastLogMs >= LOG_INTERVAL_MS) {
          lastLogMs = now;
          logSampleAndSendBT(
            elapsed_s,
            capacity_mAh,
            lastUbat_V,
            lastI_mA,
            lastTemp_C
          );
        }

        // warunek konca: Ubat <= 3.0 V
        if (lastUbat_V <= 3.0f && doSample) {
          Serial.println("TEST finished: U <= 3.0V");

          digitalWrite(PIN_LOAD, LOW);
          digitalWrite(PIN_LED_B, LOW);
          digitalWrite(PIN_LED_G, HIGH);

          testDuration_s = elapsed_s;  // zapamietaj czas testu
          state = STATE_FINISHED;
        }

        // B2 -> STOP (ręczne przerwanie)
        if (b2Pressed) {
          Serial.println("TEST aborted by B2");

          digitalWrite(PIN_LOAD, LOW);
          digitalWrite(PIN_LED_B, LOW);
          digitalWrite(PIN_LED_G, HIGH);

          testDuration_s = elapsed_s;  // czas do momentu przerwania
          state = STATE_FINISHED;
        }

        break;
      }

    case STATE_FINISHED: {
        digitalWrite(PIN_LOAD, LOW);
        digitalWrite(PIN_LED_B, LOW);
        digitalWrite(PIN_LED_G, HIGH);

        // pokazujemy zamrożony czas testu
        elapsed_s = testDuration_s;

        // jednorazowo wyślij cały log po zakończeniu
        if (!logSentAfterFinish) {
          sendWholeLogOverBT();
          logSentAfterFinish = true;
        }

        // B1 -> PREPARE (restart)
        if (b1Pressed) {
          capacity_mAh    = 0.0f;
          startTestMs     = 0;
          testDuration_s  = 0;

          tempMax_C = -1000.0f;
          uMax_V    = 0.0f;
          iMax_A    = 0.0f;

          state = STATE_PREPARE;
          ensureBT(); // BT w PREPARE
          Serial.println("STATE: PREPARE");
        }

        break;
      }
  }

  // oblicz prąd w A do wyswietlenia (bieżący, dla PREPARE/TESTING)
  float current_A = lastI_mA / 1000.0f;
  if (current_A < 0) current_A = 0;

  // rysowanie OLED (aktualny stan / podsumowanie)
  drawScreen(state, capacity_mAh, lastTemp_C, lastUbat_V, current_A,
             (state == STATE_FINISHED ? testDuration_s : (startTestMs ? (now - startTestMs) / 1000 : 0)),
             tempMax_C, uMax_V, iMax_A);

  delay(50);
}
