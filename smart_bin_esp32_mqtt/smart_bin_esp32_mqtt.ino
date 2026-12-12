/*
 * =================================================================================
 * SMART BIN IOT - 3 TONG (ESP32) V2.1 WITH MQTT & WEB DASHBOARD INTEGRATION
 * 2 US luar (bersama) + 3 US dalam + 3 servo + DFPlayer + MAX7219 (96 kolom)
 * Terhubung ke Web Dashboard via MQTT shiftr.io (Dual-Core Non-Blocking)
 *
 * FITUR UTAMA:
 * - Kalibrasi Matrix tersimpan otomatis permanen ke NVS Flash saat klik 'k'
 * - Gerakan Servo Cepat & Responsif (~0.25s)
 * - Servo Auto-Detach + Pin LOW saat posisi MENUTUP (bebas tegangan PWM / awet)
 * - Wi-Fi & MQTT dipisah di Core 0 + Auto-Refresh Register MAX7219 berkala
 *   sehingga Running Text LED Matrix tidak pernah berhenti walau idle lama
 * =================================================================================
 *
 * MAX7219 (3 panel 4-in-1 = 12 modul 8x8 = 96 kolom total, 1 PIN CS: GPIO 23):
 *   ESP32 GPIO32 -> DIN panel 1 (lalu DOUT panel 1 -> DIN panel 2, DOUT panel 2 -> DIN panel 3)
 *   ESP32 GPIO33 -> CLK semua panel (dijumper bersama)
 *   ESP32 GPIO23 -> CS semua panel (dijumper bersama)
 *   VCC & GND semua panel disambung bersama
 *
 * DFPLAYER MINI (HardwareSerial UART2):
 *   ESP32 GPIO16 (RX2) <- TX DFPlayer Mini
 *   ESP32 GPIO17 (TX2) -> RX DFPlayer Mini (via resistor 1k ohm)
 *   File SD Card (FAT32, langsung di root folder):
 *     0001.mp3 = "Terima kasih"
 *     0002.mp3 = "Maaf, tong penuh"
 *     0003.mp3 = "Selamat datang" (opsional)
 *
 * SENSOR & SERVO:
 *   Sensor Luar (Orang): Trig {2, 4}, Echo {34, 35} (via divider 1k/2k)
 *   Sensor Dalam (Isi) : Trig {13, 14, 15}, Echo {36, 39, 19} (via divider 1k/2k)
 *   Servo              : GPIO {21, 22, 25} (Organik, Anorganik, B3)
 *
 * MQTT TOPICS (Broker: smartnose.cloud.shiftr.io / Port 1883):
 *   Prefix: smartbin/<DEVICE_ID>/...
 *   - smartbin/12345678/status      -> "online" / "offline"
 *   - smartbin/12345678/rssi        -> Sinyal WiFi (dBm)
 *   - smartbin/12345678/tong1/isi   -> Jarak sampah Tong 1 (cm)
 *   - smartbin/12345678/tong1/orang -> Jarak orang sensor luar (cm)
 *   - smartbin/12345678/tong1/servo -> "TERBUKA" / "TERTUTUP"
 *   - smartbin/12345678/tong1/status-> "NORMAL" / "PENUH"
 *   - smartbin/12345678/tong2/...   -> Data Tong 2 (Anorganik)
 *   - smartbin/12345678/tong3/...   -> Data Tong 3 (B3)
 *   - smartbin/12345678/led_system  -> "HIJAU (Normal)" / "MERAH (Penuh)"
 *   - smartbin/12345678/matrix_text -> Teks scrolling running di Matrix
 *   - smartbin/12345678/dfplayer    -> Status audio DFPlayer
 *
 * KALIBRASI MATRIX (Serial Monitor 115200, kirim 1 huruf):
 *   k = simpan setting permanen & beralih mode teks / garis
 *   1 / 2 / 3 = balik arah kolom panel kiri / tengah / kanan
 *   x = tukar posisi panel kiri <-> tengah
 *   y = tukar posisi panel tengah <-> kanan
 *   r = balik baris (atas-bawah)
 *   h = ganti tipe hardware (FC16 -> GENERIC -> PAROLA -> ICSTATION)
 *   d = reset kalibrasi ke default (Panel 1 -> Panel 2 -> Panel 3)
 *   ? = tampilkan pengaturan saat ini
 */

#include <Arduino.h>
#include <DFRobotDFPlayerMini.h>
#include <ESP32Servo.h>
#include <HardwareSerial.h>
#include <MD_MAX72xx.h>
#include <Preferences.h> // Penyimpanan permanen NVS Flash ESP32
#include <PubSubClient.h>
#include <WiFi.h>

// ================= PENGATURAN WI-FI & MQTT =================
const char *WIFI_SSID = "rizqi’s iPhone"; // Masukkan SSID Wi-Fi
const char *WIFI_PASS = "rizqimaulana";   // Masukkan Password Wi-Fi

// Broker MQTT shiftr.io sesuai konfigurasi Dashboard (app.js)
const char *MQTT_BROKER = "smartnose.cloud.shiftr.io";
const int MQTT_PORT = 1883;
const char *MQTT_USER = "smartnose";
const char *MQTT_PASS = "sPMWfLIuQ2JT72FV";
const char *DEVICE_ID = "12345678"; // Sesuai Serial Number default di dashboard

WiFiClient espClient;
PubSubClient mqttClient(espClient);
Preferences prefs;

// Mutex sinkronisasi antar Core 0 (Jaringan/MQTT) dan Core 1 (Matrix/Sensor/Servo)
portMUX_TYPE netMux = portMUX_INITIALIZER_UNLOCKED;

unsigned long tCobaWiFi = 0;
unsigned long tCobaMQTT = 0;
unsigned long tKirimTelemetry = 0;
const unsigned long INTERVAL_TELEMETRY = 1500; // Kirim telemetry berkala tiap 1.5 detik
volatile bool telemetrySegera = false;

char statusDfplayer[40] = "Standby";
unsigned long tMulaiPutar = 0;

// ================= MATRIX (1 PIN CS: GPIO 23, SISANYA DIJUMPER) =================
#define JUMLAH_PANEL 3
#define MATRIX_PER_PANEL 4                            // 1 panel = 4 matriks 8x8
#define TOTAL_MODUL (JUMLAH_PANEL * MATRIX_PER_PANEL) // 12 modul (96 kolom)
#define KOLOM_PANEL (MATRIX_PER_PANEL * 8)            // 32 kolom per panel
#define LEBAR_LAYAR (TOTAL_MODUL * 8)                 // 96 kolom total
#define DATA_PIN 32                                   // DIN ESP32 -> DIN panel 1
#define CLK_PIN 33                                    // CLK ESP32 -> CLK semua panel (dijumper)
#define CS_PIN 23                                     // CS ESP32 -> CS semua panel (dijumper)
#define MATRIX_INTENSITY 3                            // 0-15
#define MATRIX_CHAR_SPACE 1                           // jarak antar huruf (kolom)

MD_MAX72XX *mx = nullptr;

// ===== KALIBRASI MATRIX (Tersimpan otomatis permanen ke NVS Flash) =====
const uint8_t MATRIX_CFG_VER = 2; // Versi konfigurasi (otomatis reset setting lama saat update)
bool modeKalibrasi = false;       // default false; kirim 'k' utk kalibrasi
bool balikBaris = false;          // true jika huruf terbalik atas-bawah
bool BALIK_KOLOM_PANEL[JUMLAH_PANEL] = {true, true, true};
// Urutan layar KIRI -> TENGAH -> KANAN ke indeks panel fisik (0=Panel 1 DIN ESP32, 1=Panel 2, 2=Panel 3)
// Dengan {2, 1, 0}, running text masuk dari KANAN (Panel 1) -> lanjut ke Panel 2 -> berakhir di Panel 3
uint8_t urutanPanel[JUMLAH_PANEL] = {2, 1, 0};
uint8_t hwIdx = 0;
const MD_MAX72XX::moduleType_t HW_LIST[4] = {
    MD_MAX72XX::FC16_HW, MD_MAX72XX::GENERIC_HW,
    MD_MAX72XX::PAROLA_HW, MD_MAX72XX::ICSTATION_HW};
const char *HW_NAMA[4] = {"FC16_HW", "GENERIC_HW", "PAROLA_HW", "ICSTATION_HW"};

// ================= PIN =================
#define JUMLAH_TONG 3
#define JUMLAH_LUAR 2

const int PIN_TRIG_LUAR[JUMLAH_LUAR] = {2, 4};
const int PIN_ECHO_LUAR[JUMLAH_LUAR] = {34, 35}; // via divider 1k/2k
const int PIN_TRIG_DALAM[JUMLAH_TONG] = {13, 14, 15};
const int PIN_ECHO_DALAM[JUMLAH_TONG] = {36, 39, 19}; // via divider 1k/2k
const int PIN_SERVO[JUMLAH_TONG] = {21, 22, 25};
const char *NAMA_TONG[JUMLAH_TONG] = {"ORGANIK", "ANORGANIK", "B3"};

// Antrean perintah servo dari MQTT (Core 0 -> Core 1): -1 = kosong, 0 = TUTUP, 1 = BUKA
volatile int8_t cmdServoMqtt[JUMLAH_TONG] = {-1, -1, -1};

// ================= DFPLAYER (GPIO 16 & 17) =================
#define PIN_MP3_RX 16 // RX ESP32 (RX2) <- TX DFPlayer Mini
#define PIN_MP3_TX 17 // TX ESP32 (TX2) -> RX DFPlayer Mini (via resistor 1k)

HardwareSerial mp3Serial(2); // UART2
DFRobotDFPlayerMini player;
bool mp3Siap = false;

Servo myservo[JUMLAH_TONG];

// ================= PARAMETER =================
const int BATAS_BUKA = 35;   // cm, sensor luar
const int BATAS_PENUH = 38;  // cm, sensor dalam
const int BATAS_KOSONG = 40; // cm, sensor dalam (histeresis)
const int POSISI_TUTUP = 0;
const int POSISI_BUKA = 190;

const unsigned long TUNDA_TUTUP = 3000;        // ms setelah tangan pergi
const unsigned long MIN_BUKA = 3500;           // ms minimal terbuka
const unsigned long MAX_BUKA = 20000;          // ms paksa tutup (pengaman)
const unsigned long JEDA_SETELAH_TUTUP = 4500; // ms sebelum cek isi / buka lagi
const unsigned long COOLDOWN_PENUH = 8000;     // ms antar suara "penuh"
const unsigned long INTERVAL_SENSOR = 30;      // ms antar pembacaan (1 sensor/tick)

const int VOLUME_MP3 = 30;                  // 0-30
const bool SUARA_SELAMAT_DATANG = true;     // track 0003
const bool SERVO_DETACH_SAAT_TUTUP = true;  // true = matikan sinyal PWM (0V via release) saat posisi menutup agar servo awet
const unsigned long SERVO_SETTLE_MS = 1000; // jeda 1 detik setelah sampai 0° agar tutup rapat dulu sebelum PWM dimatikan

// ================= STATE =================
bool terbuka = false;
bool sudahPenuh[JUMLAH_TONG] = {false, false, false};
unsigned long waktuBuka = 0, waktuTerakhirOrang = 0, waktuTutup = 0;
unsigned long waktuSuaraPenuh = 0;

int jarakLuar[JUMLAH_LUAR] = {999, 999};
int jarakDalam[JUMLAH_TONG] = {999, 999, 999};
int cntOrang[JUMLAH_LUAR] = {0, 0};
int cntPenuh[JUMLAH_TONG] = {0, 0, 0};
int cntKosong[JUMLAH_TONG] = {0, 0, 0};

unsigned long servoGerakAt[JUMLAH_TONG] = {0, 0, 0};
bool servoAktif[JUMLAH_TONG] = {false, false, false};

// matrix
char matrixBuf[64] = "AYO BUANG SAMPAH";
bool msgAktif = false;
bool idleDirty = true;
unsigned long msgSampai = 0;

uint8_t kolomBuf[900]; // teks yang sudah diubah jadi deretan kolom
uint16_t jumlahKolom = 0;
uint16_t offsetGeser = 0;
uint16_t kecepatanGeser = 45; // ms per geser (besar = lambat)
unsigned long tGeser = 0;
unsigned long tRefreshMatrix = 0;
const unsigned long INTERVAL_REFRESH_MATRIX = 15000; // Auto-refresh register MAX7219 tiap 15 detik

// scheduler sensor
unsigned long tSensor = 0;
uint8_t tick = 0, idxLuar = 0, idxDalam = 0;

// Forward declarations (tanpa default argument agar aman di Arduino IDE)
void gerakServo(int i, int pos);
void mintaKirimTelemetry();
void kirimMqtt(const char *subtopic, const char *payload, bool retain);
void kirimMqtt(const char *subtopic, const char *payload);
void publishTelemetry();
void simpanPengaturanMatrix();
void muatPengaturanMatrix();
void bangunIdle();

// ================= NVS FLASH KALIBRASI MATRIX =================
void simpanPengaturanMatrix() {
  prefs.begin("mat_cfg", false);
  prefs.putUChar("ver", MATRIX_CFG_VER);
  prefs.putBool("cal", modeKalibrasi);
  prefs.putBool("row", balikBaris);
  prefs.putBool("c0", BALIK_KOLOM_PANEL[0]);
  prefs.putBool("c1", BALIK_KOLOM_PANEL[1]);
  prefs.putBool("c2", BALIK_KOLOM_PANEL[2]);
  prefs.putUChar("p0", urutanPanel[0]);
  prefs.putUChar("p1", urutanPanel[1]);
  prefs.putUChar("p2", urutanPanel[2]);
  prefs.putUChar("hw", hwIdx);
  prefs.putBool("saved", true);
  prefs.end();
  Serial.println("[NVS] Pengaturan matrix berhasil disimpan permanen ke memori Flash ESP32!");
}

void muatPengaturanMatrix() {
  prefs.begin("mat_cfg", true);
  if (prefs.getBool("saved", false) &&
      prefs.getUChar("ver", 0) == MATRIX_CFG_VER) {
    modeKalibrasi = prefs.getBool("cal", false);
    balikBaris = prefs.getBool("row", false);
    BALIK_KOLOM_PANEL[0] = prefs.getBool("c0", true);
    BALIK_KOLOM_PANEL[1] = prefs.getBool("c1", true);
    BALIK_KOLOM_PANEL[2] = prefs.getBool("c2", true);
    urutanPanel[0] = prefs.getUChar("p0", 2);
    urutanPanel[1] = prefs.getUChar("p1", 1);
    urutanPanel[2] = prefs.getUChar("p2", 0);
    hwIdx = prefs.getUChar("hw", 0);
    if (hwIdx >= 4)
      hwIdx = 0;
    Serial.println("[NVS] Pengaturan matrix berhasil dimuat dari Flash!");
  } else {
    Serial.println("[NVS] Memakai urutan standar daisy-chain (Panel 1 -> Panel 2 -> Panel 3).");
  }
  prefs.end();
}

uint8_t balikBit(uint8_t b) {
  b = (b & 0xF0) >> 4 | (b & 0x0F) << 4;
  b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
  b = (b & 0xAA) >> 1 | (b & 0x55) << 1;
  return b;
}

// Tulis 1 kolom global (0..95) ke panel & kolom fisik yang benar
void tulisKolom(uint16_t x, uint8_t val) {
  if (!mx)
    return;
  uint8_t posisi = x / KOLOM_PANEL;
  uint8_t lokal = x % KOLOM_PANEL;
  uint8_t c = BALIK_KOLOM_PANEL[posisi] ? (KOLOM_PANEL - 1 - lokal) : lokal;
  uint8_t targetPanel = urutanPanel[posisi];
  uint16_t globalCol = (targetPanel * KOLOM_PANEL) + c;
  if (balikBaris)
    val = balikBit(val);
  mx->setColumn(globalCol, val);
}

// ================= SENSOR =================
int bacaUltrasonik(int trig, int echo) {
  digitalWrite(trig, LOW);
  delayMicroseconds(3);
  digitalWrite(trig, HIGH);
  delayMicroseconds(10);
  digitalWrite(trig, LOW);
  long dur = pulseIn(echo, HIGH, 12000); // ~2 m
  if (dur == 0)
    return 999;
  return (int)(dur * 0.0343 / 2.0);
}

// ================= SERVO (CEPAT ~0.25s + AUTO-MATIKAN SINYAL SAAT TUTUP) =================
const int SERVO_STEP = 6;               // derajat per langkah (lebih besar = lebih cepat)
const unsigned long SERVO_INTERVAL = 8; // ms per langkah (lebih kecil = lebih cepat)

int servoPosSekarang[JUMLAH_TONG] = {POSISI_TUTUP, POSISI_TUTUP, POSISI_TUTUP};
int servoPosTarget[JUMLAH_TONG] = {POSISI_TUTUP, POSISI_TUTUP, POSISI_TUTUP};
unsigned long servoLangkahAt[JUMLAH_TONG] = {0, 0, 0};

void matikanSinyalServo(int i) {
  // Gunakan release() bawaan ESP32Servo (ledcWrite duty = 0 -> 0V murni tanpa pulsa PWM)
  // Tanpa detach/re-attach LEDC agar aman dari bug re-attach di ESP32 Core 3.x
  if (myservo[i].attached()) {
    myservo[i].release();
  }
  servoAktif[i] = false;
}

void gerakServo(int i, int pos) {
  // Jika sudah di posisi tutup dan sinyal sudah mati (idle), jangan bangunkan servo lagi
  if (pos == POSISI_TUTUP && servoPosSekarang[i] == POSISI_TUTUP && !servoAktif[i]) {
    portENTER_CRITICAL(&netMux);
    servoPosTarget[i] = POSISI_TUTUP;
    portEXIT_CRITICAL(&netMux);
    return;
  }

  if (!myservo[i].attached()) {
    myservo[i].setPeriodHertz(50);
    myservo[i].attach(PIN_SERVO[i], 500, 2400);
  }

  portENTER_CRITICAL(&netMux);
  servoPosTarget[i] = pos;
  portEXIT_CRITICAL(&netMux);

  servoAktif[i] = true;
  servoGerakAt[i] = millis();
  servoLangkahAt[i] = 0; // Langsung eksekusi langkah pertama tanpa jeda
}

void updateServo() {
  unsigned long now = millis();
  for (int i = 0; i < JUMLAH_TONG; i++) {
    int target = servoPosTarget[i];
    if (servoPosSekarang[i] != target) {
      if (now - servoLangkahAt[i] >= SERVO_INTERVAL) {
        servoLangkahAt[i] = now;
        int selisih = target - servoPosSekarang[i];
        if (abs(selisih) <= SERVO_STEP)
          servoPosSekarang[i] = target;
        else
          servoPosSekarang[i] += (selisih > 0) ? SERVO_STEP : -SERVO_STEP;

        if (!myservo[i].attached()) {
          myservo[i].setPeriodHertz(50);
          myservo[i].attach(PIN_SERVO[i], 500, 2400);
        }
        myservo[i].write(servoPosSekarang[i]);
        servoGerakAt[i] = now;
      }
    } else if (SERVO_DETACH_SAAT_TUTUP &&
               target == POSISI_TUTUP &&
               servoAktif[i] &&
               (now - servoGerakAt[i] >= SERVO_SETTLE_MS)) {
      // Begitu servo sudah benar-benar menutup rapat, matikan pulsa PWM (0V) agar servo dingin & awet
      matikanSinyalServo(i);
      Serial.printf("[SERVO] Tong %s tertutup -> sinyal PWM dimatikan (0V idle aman)\n", NAMA_TONG[i]);
    }
  }
}

// ================= SUARA =================
void setStatusDfplayer(const char *teks) {
  portENTER_CRITICAL(&netMux);
  strncpy(statusDfplayer, teks, sizeof(statusDfplayer) - 1);
  statusDfplayer[sizeof(statusDfplayer) - 1] = '\0';
  portEXIT_CRITICAL(&netMux);
  mintaKirimTelemetry();
}

void putarSuara(int track) {
  if (track == 1)
    setStatusDfplayer("Track 1: Terima Kasih");
  else if (track == 2)
    setStatusDfplayer("Track 2: Maaf Penuh");
  else if (track == 3)
    setStatusDfplayer("Track 3: Selamat Datang");

  tMulaiPutar = millis();

  if (!mp3Siap)
    return;
  player.play(track); // memutar 000N.mp3
}

void inisialisasiDFPlayer() {
  mp3Serial.begin(9600, SERIAL_8N1, PIN_MP3_RX, PIN_MP3_TX);
  delay(1000); // beri waktu DFPlayer boot

  Serial.println("Menghubungkan ke DFPlayer (Pin 16 RX, 17 TX)...");
  if (!player.begin(mp3Serial, /*isACK=*/true, /*doReset=*/true)) {
    Serial.println("[WARN] DFPlayer gagal! Cek wiring, resistor 1k & SD card. Sistem lanjut tanpa suara.");
    mp3Siap = false;
    return;
  }

  Serial.println("[OK] DFPlayer OK");
  mp3Siap = true;
  player.setTimeOut(500);
  player.outputDevice(DFPLAYER_DEVICE_SD);
  player.volume(VOLUME_MP3);
  player.EQ(DFPLAYER_EQ_NORMAL);
}

void updateDFPlayer() {
  // Reset otomatis ke Standby jika audio selesai atau timeout 5 detik
  if (strcmp(statusDfplayer, "Standby") != 0 && millis() - tMulaiPutar > 5000) {
    setStatusDfplayer("Standby");
  }

  if (!mp3Siap)
    return;
  if (player.available()) {
    uint8_t type = player.readType();
    int value = player.read();
    Serial.printf("[MP3] Event type=%d value=%d\n", type, value);
    // DFPlayer selesai memutar audio (type == 512 / DFPlayerPlayFinished)
    if (type == 512 || type == DFPlayerPlayFinished) {
      setStatusDfplayer("Standby");
    }
  }
}

// ================= MATRIX (1 PIN CS: GPIO 23, 12 MODUL 8x8) =================
// Segarkan register kontrol MAX7219 secara halus tanpa clear/kedip
// Mencegah chip MAX7219 masuk shutdown/hang karena noise/ripple saat idle lama
void segarkanRegisterMatrix() {
  if (!mx)
    return;
  mx->control(MD_MAX72XX::SHUTDOWN, MD_MAX72XX::OFF);
  mx->control(MD_MAX72XX::TEST, MD_MAX72XX::OFF);
  mx->control(MD_MAX72XX::SCANLIMIT, 7);
  mx->control(MD_MAX72XX::INTENSITY, MATRIX_INTENSITY);
}

void inisialisasiMatrix() {
  if (mx) {
    delete mx;
    mx = nullptr;
  }
  mx = new MD_MAX72XX(HW_LIST[hwIdx], DATA_PIN, CLK_PIN, CS_PIN, TOTAL_MODUL);
  mx->begin();
  segarkanRegisterMatrix();
  mx->clear();
  tRefreshMatrix = millis();
}

// Ubah teks jadi deretan kolom, dengan ruang kosong di awal & akhir
void siapkanKolom(const char *t) {
  jumlahKolom = 0;
  for (uint16_t i = 0; i < LEBAR_LAYAR; i++)
    kolomBuf[jumlahKolom++] = 0;

  uint8_t buf[12];
  for (const char *p = t; *p; p++) {
    if (jumlahKolom + 12 + MATRIX_CHAR_SPACE + LEBAR_LAYAR > sizeof(kolomBuf))
      break;
    uint8_t w = mx->getChar((uint8_t)*p, sizeof(buf), buf);
    for (uint8_t i = 0; i < w; i++)
      kolomBuf[jumlahKolom++] = buf[i];
    for (uint8_t s = 0; s < MATRIX_CHAR_SPACE; s++)
      kolomBuf[jumlahKolom++] = 0;
  }

  for (uint16_t i = 0; i < LEBAR_LAYAR; i++)
    kolomBuf[jumlahKolom++] = 0;
}

// Gambar satu frame ke panel 96 kolom
void gambarFrame(uint16_t offset) {
  if (!mx || jumlahKolom < LEBAR_LAYAR)
    return;
  if (offset > jumlahKolom - LEBAR_LAYAR)
    offset = 0;
  mx->control(MD_MAX72XX::UPDATE, MD_MAX72XX::OFF);
  for (uint16_t x = 0; x < LEBAR_LAYAR; x++)
    tulisKolom(x, kolomBuf[offset + x]);
  mx->control(MD_MAX72XX::UPDATE, MD_MAX72XX::ON);
}

// Garis vertikal menyapu dari kolom 0 sampai 95 (untuk kalibrasi)
void kalibrasi() {
  static uint16_t pos = 0;
  static unsigned long t = 0;
  if (millis() - t < 60)
    return;
  t = millis();

  if (!mx)
    return;
  mx->control(MD_MAX72XX::UPDATE, MD_MAX72XX::OFF);
  for (uint16_t x = 0; x < LEBAR_LAYAR; x++)
    tulisKolom(x, (x == pos) ? 0xFF : 0x00);
  mx->control(MD_MAX72XX::UPDATE, MD_MAX72XX::ON);

  pos = (pos + 1) % LEBAR_LAYAR;
}

void cetakStatusMatrix() {
  Serial.printf("[CFG] kalibrasi=%d balikBaris=%d BALIK_KOLOM_PANEL={%d,%d,%d} urutanPanel={%d,%d,%d} HW=%s\n",
                modeKalibrasi, balikBaris, BALIK_KOLOM_PANEL[0],
                BALIK_KOLOM_PANEL[1], BALIK_KOLOM_PANEL[2], urutanPanel[0],
                urutanPanel[1], urutanPanel[2], HW_NAMA[hwIdx]);
}

// Perintah kalibrasi lewat Serial Monitor
void handleSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r' || c == ' ')
      continue;
    bool ubah = true;
    switch (c) {
    case 'k':
      modeKalibrasi = !modeKalibrasi;
      simpanPengaturanMatrix(); // Disimpan otomatis saat klik 'k'
      if (!modeKalibrasi)
        idleDirty = true;
      break;
    case '1':
      BALIK_KOLOM_PANEL[0] = !BALIK_KOLOM_PANEL[0];
      simpanPengaturanMatrix();
      break;
    case '2':
      BALIK_KOLOM_PANEL[1] = !BALIK_KOLOM_PANEL[1];
      simpanPengaturanMatrix();
      break;
    case '3':
      BALIK_KOLOM_PANEL[2] = !BALIK_KOLOM_PANEL[2];
      simpanPengaturanMatrix();
      break;
    case 'r':
      balikBaris = !balikBaris;
      simpanPengaturanMatrix();
      break;
    case 'x': {
      uint8_t t = urutanPanel[0];
      urutanPanel[0] = urutanPanel[1];
      urutanPanel[1] = t;
      simpanPengaturanMatrix();
    } break;
    case 'y': {
      uint8_t t = urutanPanel[1];
      urutanPanel[1] = urutanPanel[2];
      urutanPanel[2] = t;
      simpanPengaturanMatrix();
    } break;
    case 'h':
      hwIdx = (hwIdx + 1) % 4;
      inisialisasiMatrix();
      simpanPengaturanMatrix();
      break;
    case 'd':
      modeKalibrasi = false;
      balikBaris = false;
      BALIK_KOLOM_PANEL[0] = true;
      BALIK_KOLOM_PANEL[1] = true;
      BALIK_KOLOM_PANEL[2] = true;
      urutanPanel[0] = 2;
      urutanPanel[1] = 1;
      urutanPanel[2] = 0;
      hwIdx = 0;
      inisialisasiMatrix();
      simpanPengaturanMatrix();
      idleDirty = true;
      Serial.println("[MATRIX] Reset ke pengaturan default (Panel 1 -> Panel 2 -> Panel 3)");
      break;
    case '?':
      break;
    default:
      ubah = false;
      break;
    }
    if (ubah)
      cetakStatusMatrix();
  }
}

// Running text melintasi layar 96 kolom
void tampilScroll(const char *t, uint16_t speed) {
  portENTER_CRITICAL(&netMux);
  strncpy(matrixBuf, t, sizeof(matrixBuf) - 1);
  matrixBuf[sizeof(matrixBuf) - 1] = 0;
  portEXIT_CRITICAL(&netMux);

  siapkanKolom(matrixBuf);
  offsetGeser = 0;
  kecepatanGeser = speed;
  tGeser = millis();
  if (!modeKalibrasi)
    gambarFrame(0);

  // Minta Core 0 mengirim update teks matrix ke Dashboard
  mintaKirimTelemetry();
}

void tampilScroll(const char *t) { tampilScroll(t, 35); }

void pesanSementara(const char *t, unsigned long durasi) {
  tampilScroll(t);
  msgAktif = true;
  msgSampai = millis() + durasi;
}

void bangunIdle() {
  char bufIdle[64];
  bufIdle[0] = '\0';
  size_t pos = 0;

  for (int i = 0; i < JUMLAH_TONG; i++) {
    if (sudahPenuh[i]) {
      if (pos > 0) {
        pos += snprintf(bufIdle + pos, sizeof(bufIdle) - pos, "  -  ");
      }
      pos += snprintf(bufIdle + pos, sizeof(bufIdle) - pos, "TONG %s PENUH", NAMA_TONG[i]);
    }
  }
  if (pos == 0) {
    snprintf(bufIdle, sizeof(bufIdle), "AYO BUANG SAMPAH");
  }
  tampilScroll(bufIdle, 45);
}

void updateMatrix() {
  unsigned long now = millis();

  // Auto-refresh register kontrol MAX7219 berkala (anti-blank / anti-freeze saat idle lama)
  if (now - tRefreshMatrix >= INTERVAL_REFRESH_MATRIX) {
    tRefreshMatrix = now;
    segarkanRegisterMatrix();
  }

  if (modeKalibrasi) {
    kalibrasi();
    return;
  }

  if (msgAktif && (long)(now - msgSampai) >= 0) {
    msgAktif = false;
    idleDirty = true;
  }
  if (!msgAktif && idleDirty) {
    bangunIdle();
    idleDirty = false;
  }

  // Pengaman jika buffer belum terisi
  if (jumlahKolom <= LEBAR_LAYAR) {
    bangunIdle();
    return;
  }

  if (now - tGeser < kecepatanGeser)
    return;
  tGeser = now;

  gambarFrame(offsetGeser);
  offsetGeser++;
  if (offsetGeser > jumlahKolom - LEBAR_LAYAR) {
    offsetGeser = 0; // ulangi scroll terus menerus tanpa pernah berhenti
    segarkanRegisterMatrix();
  }
}

// ================= MQTT & JARINGAN (CORE 0 - NON-BLOCKING) =================
void mintaKirimTelemetry() {
  telemetrySegera = true;
}

void kirimMqtt(const char *subtopic, const char *payload, bool retain) {
  if (!mqttClient.connected())
    return;
  char topikLengkap[96];
  snprintf(topikLengkap, sizeof(topikLengkap), "smartbin/%s/%s", DEVICE_ID, subtopic);
  mqttClient.publish(topikLengkap, payload, retain);
}

void kirimMqtt(const char *subtopic, const char *payload) {
  kirimMqtt(subtopic, payload, true);
}

void publishTelemetry() {
  if (!mqttClient.connected())
    return;

  // Ambil snapshot data dengan aman (tanpa blocking Core 1)
  int snapDalam[JUMLAH_TONG];
  int snapLuar[JUMLAH_LUAR];
  int snapServo[JUMLAH_TONG];
  bool snapPenuh[JUMLAH_TONG];
  char snapMatrix[64];
  char snapDfplayer[40];

  portENTER_CRITICAL(&netMux);
  for (int i = 0; i < JUMLAH_TONG; i++) {
    snapDalam[i] = jarakDalam[i];
    snapServo[i] = servoPosTarget[i];
    snapPenuh[i] = sudahPenuh[i];
  }
  for (int k = 0; k < JUMLAH_LUAR; k++) {
    snapLuar[k] = jarakLuar[k];
  }
  strncpy(snapMatrix, matrixBuf, sizeof(snapMatrix));
  snapMatrix[sizeof(snapMatrix) - 1] = '\0';
  strncpy(snapDfplayer, statusDfplayer, sizeof(snapDfplayer));
  snapDfplayer[sizeof(snapDfplayer) - 1] = '\0';
  portEXIT_CRITICAL(&netMux);

  char numBuf[16];

  // 1. Status ESP32 & WiFi RSSI
  kirimMqtt("status", "online");
  snprintf(numBuf, sizeof(numBuf), "%d", WiFi.RSSI());
  kirimMqtt("rssi", numBuf);

  // 2. Tong 1 (Organik)
  snprintf(numBuf, sizeof(numBuf), "%d", snapDalam[0]);
  kirimMqtt("tong1/isi", numBuf);
  snprintf(numBuf, sizeof(numBuf), "%d", snapLuar[0]);
  kirimMqtt("tong1/orang", numBuf);
  kirimMqtt("tong1/servo", (snapServo[0] == POSISI_BUKA) ? "TERBUKA" : "TERTUTUP");
  kirimMqtt("tong1/status", snapPenuh[0] ? "PENUH" : "NORMAL");

  // 3. Tong 2 (Anorganik)
  snprintf(numBuf, sizeof(numBuf), "%d", snapDalam[1]);
  kirimMqtt("tong2/isi", numBuf);
  snprintf(numBuf, sizeof(numBuf), "%d", snapLuar[1]);
  kirimMqtt("tong2/orang", numBuf);
  kirimMqtt("tong2/servo", (snapServo[1] == POSISI_BUKA) ? "TERBUKA" : "TERTUTUP");
  kirimMqtt("tong2/status", snapPenuh[1] ? "PENUH" : "NORMAL");

  // 4. Tong 3 (B3)
  snprintf(numBuf, sizeof(numBuf), "%d", snapDalam[2]);
  kirimMqtt("tong3/isi", numBuf);
  int orangTerdekat = (snapLuar[0] < snapLuar[1]) ? snapLuar[0] : snapLuar[1];
  snprintf(numBuf, sizeof(numBuf), "%d", orangTerdekat);
  kirimMqtt("tong3/orang", numBuf);
  kirimMqtt("tong3/servo", (snapServo[2] == POSISI_BUKA) ? "TERBUKA" : "TERTUTUP");
  kirimMqtt("tong3/status", snapPenuh[2] ? "PENUH" : "NORMAL");

  // 5. Status Indikator Sistem & DFPlayer
  bool adaYangPenuh = (snapPenuh[0] || snapPenuh[1] || snapPenuh[2]);
  kirimMqtt("led_system", adaYangPenuh ? "MERAH (Penuh)" : "HIJAU (Normal)");
  kirimMqtt("matrix_text", snapMatrix);
  kirimMqtt("dfplayer", snapDfplayer);
}

// Callback perintah dari dashboard / MQTT (berjalan di Core 0, diteruskan ke Core 1)
void mqttCallback(char *topic, byte *payload, unsigned int length) {
  char pesan[64];
  unsigned int len = (length < sizeof(pesan) - 1) ? length : (sizeof(pesan) - 1);
  memcpy(pesan, payload, len);
  pesan[len] = '\0';

  Serial.printf("[MQTT RX] %s -> %s\n", topic, pesan);

  int8_t aksi = (strcmp(pesan, "BUKA") == 0) ? 1 : 0;
  portENTER_CRITICAL(&netMux);
  if (strstr(topic, "cmd/servo1"))
    cmdServoMqtt[0] = aksi;
  else if (strstr(topic, "cmd/servo2"))
    cmdServoMqtt[1] = aksi;
  else if (strstr(topic, "cmd/servo3"))
    cmdServoMqtt[2] = aksi;
  portEXIT_CRITICAL(&netMux);
}

// Eksekusi perintah servo dari MQTT dengan aman di Core 1
void prosesPerintahMqtt() {
  int8_t lokalCmd[JUMLAH_TONG];
  portENTER_CRITICAL(&netMux);
  for (int i = 0; i < JUMLAH_TONG; i++) {
    lokalCmd[i] = cmdServoMqtt[i];
    cmdServoMqtt[i] = -1;
  }
  portEXIT_CRITICAL(&netMux);

  bool adaPerintah = false;
  for (int i = 0; i < JUMLAH_TONG; i++) {
    if (lokalCmd[i] == 1) {
      gerakServo(i, POSISI_BUKA);
      adaPerintah = true;
    } else if (lokalCmd[i] == 0) {
      gerakServo(i, POSISI_TUTUP);
      adaPerintah = true;
    }
  }
  if (adaPerintah) {
    mintaKirimTelemetry();
  }
}

void hubungkanMQTT() {
  if (WiFi.status() != WL_CONNECTED)
    return;

  char clientId[40];
  snprintf(clientId, sizeof(clientId), "ESP32-SmartBin-%s-%04X", DEVICE_ID,
           (uint16_t)random(0xFFFF));

  char willTopic[96];
  snprintf(willTopic, sizeof(willTopic), "smartbin/%s/status", DEVICE_ID);

  Serial.print("[MQTT] Menghubungkan ke broker: ");
  Serial.print(MQTT_BROKER);
  Serial.print("... ");

  // Last Will: jika putus tiba-tiba, broker otomatis publish offline
  if (mqttClient.connect(clientId, MQTT_USER, MQTT_PASS, willTopic, 1, true, "offline")) {
    Serial.println("[TERHUBUNG]");
    kirimMqtt("status", "online");

    // Subscribe command topic
    char subCmd[96];
    snprintf(subCmd, sizeof(subCmd), "smartbin/%s/cmd/#", DEVICE_ID);
    mqttClient.subscribe(subCmd);
    mqttClient.subscribe("smartbin/cmd/#");

    publishTelemetry();
  } else {
    Serial.printf("[GAGAL] rc=%d\n", mqttClient.state());
  }
}

// Task latar belakang di Core 0: Wi-Fi & MQTT tidak akan pernah membekukan LED Matrix di Core 1
void taskJaringan(void *pvParameters) {
  (void)pvParameters;
  for (;;) {
    unsigned long now = millis();

    // 1. Kelola Wi-Fi
    if (WiFi.status() != WL_CONNECTED) {
      if (now - tCobaWiFi >= 15000) { // Coba reconnect lembut tiap 15 detik
        tCobaWiFi = now;
        Serial.println("[WIFI] Menghubungkan ulang ke Wi-Fi...");
        WiFi.reconnect();
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    // 2. Kelola MQTT
    if (!mqttClient.connected()) {
      if (now - tCobaMQTT >= 5000) { // Coba hubungkan tiap 5 detik
        tCobaMQTT = now;
        hubungkanMQTT();
      }
    } else {
      mqttClient.loop();

      // 3. Kirim Telemetry Berkala atau Segera saat ada event
      if (telemetrySegera || (now - tKirimTelemetry >= INTERVAL_TELEMETRY)) {
        telemetrySegera = false;
        tKirimTelemetry = now;
        publishTelemetry();
      }
    }

    vTaskDelay(pdMS_TO_TICKS(20)); // Beri napas ke IDLE Core 0 agar watchdog aman
  }
}

// ================= EVALUASI SENSOR =================
bool adaOrang() {
  for (int k = 0; k < JUMLAH_LUAR; k++)
    if (cntOrang[k] >= 1)
      return true;
  return false;
}

bool orangTerkonfirmasi() {
  for (int k = 0; k < JUMLAH_LUAR; k++)
    if (cntOrang[k] >= 2)
      return true;
  return false;
}

void evaluasiLuar(int k) {
  int d = jarakLuar[k];
  if (d > 1 && d <= BATAS_BUKA)
    cntOrang[k]++;
  else
    cntOrang[k] = 0;
  if (cntOrang[k] >= 1)
    waktuTerakhirOrang = millis();
}

void evaluasiDalam(int i) {
  // hanya ukur isi saat semua tutup tertutup & sudah tenang
  if (terbuka || millis() - waktuTutup < JEDA_SETELAH_TUTUP)
    return;
  int d = jarakDalam[i];
  if (d < 2)
    return; // pembacaan tidak valid

  if (d <= BATAS_PENUH) {
    cntPenuh[i]++;
    cntKosong[i] = 0;
  } else if (d >= BATAS_KOSONG) {
    cntKosong[i]++;
    cntPenuh[i] = 0;
  } else {
    cntPenuh[i] = 0;
    cntKosong[i] = 0;
  }

  if (!sudahPenuh[i] && cntPenuh[i] >= 4) {
    portENTER_CRITICAL(&netMux);
    sudahPenuh[i] = true;
    portEXIT_CRITICAL(&netMux);
    idleDirty = true;
    Serial.printf("[ALERT] TONG %s PENUH\n", NAMA_TONG[i]);
    pesanSementara("MAAF TONG PENUH", 8000);
    putarSuara(2);
    waktuSuaraPenuh = millis();
    mintaKirimTelemetry();
  } else if (sudahPenuh[i] && cntKosong[i] >= 4) {
    portENTER_CRITICAL(&netMux);
    sudahPenuh[i] = false;
    portEXIT_CRITICAL(&netMux);
    idleDirty = true;
    Serial.printf("[INFO] TONG %s KEMBALI NORMAL\n", NAMA_TONG[i]);
    mintaKirimTelemetry();
  }
}

void bacaSensorBergiliran() {
  if (millis() - tSensor < INTERVAL_SENSOR)
    return;
  tSensor = millis();

  if (tick % 2 == 0) { // sensor luar (lebih sering)
    int hasil = bacaUltrasonik(PIN_TRIG_LUAR[idxLuar], PIN_ECHO_LUAR[idxLuar]);
    portENTER_CRITICAL(&netMux);
    jarakLuar[idxLuar] = hasil;
    portEXIT_CRITICAL(&netMux);
    evaluasiLuar(idxLuar);
    idxLuar = (idxLuar + 1) % JUMLAH_LUAR;
  } else {          // sensor dalam
    if (!terbuka) { // saat tutup terbuka, sensor dalam bisa melihat tutup/tangan
      int hasil = bacaUltrasonik(PIN_TRIG_DALAM[idxDalam], PIN_ECHO_DALAM[idxDalam]);
      portENTER_CRITICAL(&netMux);
      jarakDalam[idxDalam] = hasil;
      portEXIT_CRITICAL(&netMux);
      evaluasiDalam(idxDalam);
    }
    idxDalam = (idxDalam + 1) % JUMLAH_TONG;
  }
  tick++;
}

// ================= LOGIKA TUTUP =================
void bukaTutup() {
  bool adaYangBuka = false;
  for (int i = 0; i < JUMLAH_TONG; i++) {
    if (!sudahPenuh[i]) {
      gerakServo(i, POSISI_BUKA);
      adaYangBuka = true;
    }
  }
  if (!adaYangBuka)
    return;
  terbuka = true;
  waktuBuka = millis();
  waktuTerakhirOrang = millis();
  Serial.println("[ACT] TUTUP TERBUKA");
  if (SUARA_SELAMAT_DATANG)
    putarSuara(3);
  mintaKirimTelemetry();
}

void tutupSemua() {
  for (int i = 0; i < JUMLAH_TONG; i++)
    gerakServo(i, POSISI_TUTUP);
  terbuka = false;
  waktuTutup = millis();
  for (int i = 0; i < JUMLAH_TONG; i++) {
    cntPenuh[i] = 0;
    cntKosong[i] = 0;
  }
  Serial.println("[ACT] TUTUP MENUTUP");
  pesanSementara("TERIMA KASIH", 8000);
  putarSuara(1);
  mintaKirimTelemetry();
}

void prosesTutup() {
  unsigned long now = millis();

  if (!terbuka) {
    if (now - waktuTutup > JEDA_SETELAH_TUTUP && orangTerkonfirmasi()) {
      bool semuaPenuh = true;
      for (int i = 0; i < JUMLAH_TONG; i++)
        if (!sudahPenuh[i])
          semuaPenuh = false;

      if (semuaPenuh) {
        if (now - waktuSuaraPenuh > COOLDOWN_PENUH) {
          waktuSuaraPenuh = now;
          pesanSementara("MAAF SEMUA TONG PENUH", 9000);
          putarSuara(2);
        }
      } else {
        bukaTutup();
      }
    }
    return;
  }

  // sedang terbuka
  bool tanganPergi = (now - waktuTerakhirOrang > TUNDA_TUTUP);
  if ((now - waktuBuka > MIN_BUKA && tanganPergi) ||
      (now - waktuBuka > MAX_BUKA)) {
    tutupSemua();
  }
}

// ================= SETUP =================
void setup() {
  Serial.begin(115200);
  Serial.println("\n[INIT] Smart Bin ESP32 V2.1 - Multi-Tong + Dual-Core MQTT");

  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  ESP32PWM::allocateTimer(2);

  for (int k = 0; k < JUMLAH_LUAR; k++) {
    pinMode(PIN_TRIG_LUAR[k], OUTPUT);
    pinMode(PIN_ECHO_LUAR[k], INPUT);
  }
  for (int i = 0; i < JUMLAH_TONG; i++) {
    pinMode(PIN_TRIG_DALAM[i], OUTPUT);
    pinMode(PIN_ECHO_DALAM[i], INPUT);
    // Attach sekali saja saat boot agar channel LEDC ESP32 Core 3.x selalu stabil,
    // lalu otomatis dilepas ke 0V (release) setelah tutup rapat di posisi 0°
    myservo[i].setPeriodHertz(50);
    myservo[i].attach(PIN_SERVO[i], 500, 2400);
    myservo[i].write(POSISI_TUTUP);
    servoPosSekarang[i] = POSISI_TUTUP;
    servoPosTarget[i] = POSISI_TUTUP;
    servoAktif[i] = true;
    servoGerakAt[i] = millis();
  }

  // Muat kalibrasi tersimpan dari Flash sebelum inisialisasi matrix
  muatPengaturanMatrix();
  inisialisasiMatrix();
  inisialisasiDFPlayer();

  waktuTutup = millis();
  idleDirty = true;
  Serial.println("[OK] Perangkat keras siap");
  Serial.println("[MATRIX] Kalibrasi: k=garis/teks 1,2,3=balik panel x,y=tukar panel r=balik baris h=tipe HW d=default ?=status");
  cetakStatusMatrix();

  // Inisialisasi Jaringan Wi-Fi & MQTT di Core 0 agar Core 1 (Matrix/Servo/Sensor) tidak pernah terganggu
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setSocketTimeout(3); // Timeout singkat 3 detik
  mqttClient.setKeepAlive(30);    // Keep-alive 30 detik
  tCobaWiFi = millis();

  xTaskCreatePinnedToCore(
      taskJaringan, // Fungsi task jaringan
      "NetTask",    // Nama task
      6144,         // Stack size (bytes)
      NULL,         // Parameter
      1,            // Prioritas
      NULL,         // Handle
      0             // Jalankan eksklusif di Core 0
  );
  Serial.println("[WIFI] Task Wi-Fi & MQTT berjalan di Core 0 (Matrix di Core 1 100% bebas lag)");
}

// ================= LOOP (CORE 1 - REAL-TIME HARDWARE) =================
void loop() {
  handleSerial();
  prosesPerintahMqtt();
  updateMatrix();
  bacaSensorBergiliran();
  prosesTutup();
  updateServo();
  updateDFPlayer();
}
