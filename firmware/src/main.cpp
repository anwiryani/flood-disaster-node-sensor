#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <PubSubClient.h>

#define uS_TO_S_FACTOR 1000000ULL

// 1 = "tidur pura-pura" (buat Wokwi), 0 = deep sleep asli (buat ESP32 beneran)
#define SIM_MODE 1
#define SIM_SPEEDUP 1 // khusus SIM_MODE: 3 = durasi tidur pura-pura 3x lebih cepat

int buzzerPIN = 25;

//=================conf dll===================================
const char *ssid = "Wokwi-GUEST";
const char *pass = "";
const char *mqttSERVER = "broker.hivemq.com"; // pake broker hivemq
const uint16_t mqttPORT = 1883;
const char *clientID = "esp32NODE_ews_itdisaster_2023_plisss_bisaaa";
const char *topicSENSOR = "ews_itdisaster_2023/sensor/data";
const char *topicACK = "ews_itdisaster_2023/sensor/ack/esp32NODE_ews_itdisaster_2023";

const float ambangALARM = 180;       // sesuaikan dengan ambang awas
const int maksPERCOBAAN = 3;         // berapa kali kirim ulang per bangun
const uint32_t tungguACKawal = 1500; // satuan ms, dikali 2 tiap percobaan (backoff)
const uint32_t batasAKTIF = 20000;   // satuan ms, kalau offline selama ini, tidur dulu

//==============================variabel dll=============================
const int window = 5;
RTC_DATA_ATTR float sensorVALUE[window]; // agar progress movAV
RTC_DATA_ATTR int readINDEX = 0;         // ga ilang pas deep sleep
RTC_DATA_ATTR float total = 0;
RTC_DATA_ATTR int sampleCOUNT = 0; // jumlah slot window yang udah keisi
RTC_DATA_ATTR int lamaTIDUR = 10;  // satuan detik, 10s untuk simulasi, aslinya 60s
RTC_DATA_ATTR uint32_t seqID = 0;  // //nomor urut record, jadi ID unik per node
String sensorTIMESTAMP;
float average = 0;
float waterLEVEL = 0;

typedef struct
{ // make struct agar semuanya bisa masuk buffer
  uint32_t id;
  float rerata;
  float mukaAIR;
  char timestamp[20];
  uint8_t alarm;
  uint8_t acked;
} dataNODE; // total 36 byte (4+4+4+20+1+1) + 2 byte padding

volatile bool newDATA = false; // flag data baru masuk
volatile bool tidur = false;   // flag penanda kondisi tidur
volatile int sampelSiklus = 0; // jumlah sampel yang masuk di siklus bangun kali ini
unsigned long tMulai = 0;      // waktu mulai siklus aktif (buat ukur t_aktif)
uint32_t jedaRECONNECT = 1000; // backoff reconnect MQTT (ms)

SemaphoreHandle_t bufMutex; // buffer diakses movAV, publish, dan callback ACK

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

//==========================rtc ram======================================
RTC_DATA_ATTR int dataLOG = 0;
const int maxLOG = 140; // 140 x 36 = 5040 byte (RTC slow memory cuma 8 KB, sisanya dipake sistem)
RTC_DATA_ATTR dataNODE sensing[maxLOG];
dataNODE snapshot[maxLOG]; // salinan buat dikirim (RAM biasa)

//===========================durasi tidur================================
// pakai nilai yang lebih besar antara rerata dan data mentah
int hitungTidur(float rerata, float mentah)
{
  float acuan = (rerata > mentah) ? rerata : mentah;
  if (acuan >= 180)
    return 8; // 8s simulasi, aslinya 30s
  if (acuan >= 120)
    return 5; // 5s simulasi, aslinya 40s
  return 10;
}

//===========================buffer=========================
// prioritaskan data terbaru, kalo buffer penuh data paling lama dibuang
// alarm dan acked yang belum dikirim dipertahankan
void bufferSIMPAN(float mentah, float rerata, const char *ts, bool alarm)
{
  xSemaphoreTake(bufMutex, portMAX_DELAY);

  if (dataLOG >= maxLOG) // kalo buffer penuh
  {
    int calonBUANG = -1;
    for (int i = 0; i < dataLOG; i++)
    {
      if (!sensing[i].alarm || sensing[i].acked) // cek ini alarm atau acked?
      {
        calonBUANG = i;
        break;
      }
    }
    if (calonBUANG >= 0)
    {
      memmove(&sensing[calonBUANG], &sensing[calonBUANG + 1], (dataLOG - calonBUANG - 1) * sizeof(dataNODE)); // geser index untuk menimpa index calonBUANG
      dataLOG--;
    }
  }

  if (dataLOG < maxLOG)
  {
    dataNODE &r = sensing[dataLOG];
    r.id = ++seqID;
    r.rerata = rerata;
    r.mukaAIR = mentah;
    strncpy(r.timestamp, ts, sizeof(r.timestamp) - 1);
    r.timestamp[sizeof(r.timestamp) - 1] = 0;
    r.alarm = alarm ? 1 : 0;
    r.acked = 0;
    dataLOG++;
  }
  else
  {
    // skenario buffer dipenuhi alarm yang belum terkirim
    Serial.println("BUFFER PENUH oleh alarm, sampel baru dibuang (alarm lokal tetap bunyi)");
  }

  xSemaphoreGive(bufMutex);
}

// hapus record yang udah di-ACK
void bersihkanACK()
{
  xSemaphoreTake(bufMutex, portMAX_DELAY);
  int tulis = 0;
  for (int i = 0; i < dataLOG; i++)
  {
    if (!sensing[i].acked)
    {
      if (tulis != i)
      {
        sensing[tulis] = sensing[i];
      }
      tulis++;
    }
  }
  for (int i = tulis; i < dataLOG; i++)
  {
    memset(&sensing[i], 0, sizeof(dataNODE)); // timpa dengan 0
  }
  dataLOG = tulis;
  xSemaphoreGive(bufMutex);
}

int salinBuffer()
{
  xSemaphoreTake(bufMutex, portMAX_DELAY);
  int n = dataLOG;
  memcpy(snapshot, sensing, n * sizeof(dataNODE)); // salin isi sensing ke snapshot
  xSemaphoreGive(bufMutex);
  return n;
}

// true kalau semua record di snapshot udah di-ACK
bool snapshotSudahACK(int n)
{
  bool beres = true;
  xSemaphoreTake(bufMutex, portMAX_DELAY);
  for (int s = 0; s < n && beres; s++)
  {
    for (int i = 0; i < dataLOG; i++)
    {
      if (sensing[i].id == snapshot[s].id && !sensing[i].acked)
      {
        beres = false;
        break;
      }
    }
  }
  xSemaphoreGive(bufMutex);
  return beres;
}

//===========================MQTT================================
// dipanggil dari mqttClient.loop() saat ada pesan di topicACK; payload = msg_id
void onMQTTmessage(char *topic, byte *payload, unsigned int length)
{
  char buf[16];
  unsigned int len = (length < sizeof(buf) - 1) ? length : sizeof(buf) - 1;
  memcpy(buf, payload, len);
  buf[len] = 0;
  uint32_t id = strtoul(buf, NULL, 10);
  Serial.printf("[ACK MASUK] raw='%s' | id=%lu\r\n", buf, id);

  xSemaphoreTake(bufMutex, portMAX_DELAY);
  for (int i = 0; i < dataLOG; i++)
  {
    if (sensing[i].id == id)
    {
      sensing[i].acked = 1;
      break;
    }
  }
  xSemaphoreGive(bufMutex);
}

bool publishRecord(const dataNODE &r)
{
  JsonDocument doc;
  doc["device"] = clientID;
  doc["msg_id"] = r.id; // B
  doc["raw data"] = r.mukaAIR;
  doc["timestamp"] = r.timestamp;
  doc["average"] = r.rerata;
  doc["alarm"] = (r.alarm != 0);

  char jsonBUFFER[256];
  serializeJson(doc, jsonBUFFER);
  return mqttClient.publish(topicSENSOR, jsonBUFFER);
}

// urutan kirim: alarm dulu, lalu telemetri terbaru -> lama
void kirimDariSnapshot(int n)
{
  for (int pass = 0; pass < 2; pass++) // pass 0 = alarm, pass 1 = telemetri biasa
  {
    for (int i = n - 1; i >= 0; i--)
    {
      bool isAlarm = (snapshot[i].alarm != 0);
      if ((pass == 0) != isAlarm)
        continue;

      if (!publishRecord(snapshot[i]))
      {
        Serial.println("publish gagal");
      }
      mqttClient.loop();
    }
  }
}

bool tungguACK(int n, uint32_t ms)
{
  unsigned long mulai = millis();
  while (millis() - mulai < ms)
  {
    mqttClient.loop(); // callback ACK kepanggil dari sini
    if (snapshotSudahACK(n))
      return true;
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  return false;
}

// kirim -> tunggu ACK -> kalau belum, kirim ulang dengan jeda makin lama (backoff)
// record yang belum di-ACK TETAP di buffer, dikirim lagi pas bangun berikutnya
bool siklusKirim()
{
  uint32_t tunggu = tungguACKawal;
  for (int k = 0; k < maksPERCOBAAN; k++)
  {
    bersihkanACK();
    int n = salinBuffer();
    if (n == 0)
      return true;

    kirimDariSnapshot(n);
    if (tungguACK(n, tunggu))
    {
      bersihkanACK();
      Serial.println("berhasil yeay! (sudah di-ACK)");
      return true;
    }

    Serial.printf("ACK belum lengkap (percobaan %d)\r\n", k + 1);
    tunggu *= 2;
    if (!mqttClient.connected())
      break;
  }
  bersihkanACK();
  Serial.println("gagalll!! data tetap di buffer");
  return false;
}

//===========================tidur=======================================
void tidurSekarang()
{
  lamaTIDUR = hitungTidur(average, waterLEVEL);
  Serial.printf("t_aktif: %lu ms | tidur %d detik | isi buffer: %d\r\n",
                millis() - tMulai, lamaTIDUR, dataLOG);
  Serial.flush();

  if (mqttClient.connected())
  {
    mqttClient.disconnect();
  }
  tidur = true; // mulai sekarang data feeder dibuang

#if SIM_MODE
  // tidur pura-pura: chip tetap nyala, RTC variable tetap hidup
  vTaskDelay(pdMS_TO_TICKS(lamaTIDUR * 1000UL / SIM_SPEEDUP));
  Serial.println("bangun (simulasi)");
  sampelSiklus = 0;
  jedaRECONNECT = 1000;
  tMulai = millis();
  tidur = false;
#else
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  esp_sleep_enable_timer_wakeup((uint64_t)lamaTIDUR * uS_TO_S_FACTOR);
  esp_deep_sleep_start(); // tidurrrr
  // catatan: GPIO (buzzer) ga ditahan pas deep sleep, tambahin gpio_hold_en kalau perlu
#endif
}

//===========================MQTT connection + publish==========================
void MQTTpublish(void *parameters)
{
  while (1)
  {
    if (!mqttClient.connected())
    {
      if (WiFi.status() == WL_CONNECTED)
      {
        Serial.println("connecting to MQTT...");
        if (mqttClient.connect(clientID))
        {
          Serial.println(" connected!");
          mqttClient.subscribe(topicACK, 1); // QoS 1 buat jalur ACK
          jedaRECONNECT = 1000;
        }
        else
        {
          Serial.print("failed, rc = ");
          Serial.println(mqttClient.state());
        }
      }

      if (!mqttClient.connected())
      {
        // sistem tidur kalo mqtt masih ga terhubung
        if (millis() - tMulai > batasAKTIF)
        {
          Serial.println("offline, tidur dulu (data aman di buffer)");
          tidurSekarang();
          continue;
        }
        vTaskDelay(pdMS_TO_TICKS(jedaRECONNECT));
        if (jedaRECONNECT < 8000)
        {
          jedaRECONNECT *= 2; // backoff
        }
        continue;
      }
    }

    mqttClient.loop();

    if (sampelSiklus >= 1 && !newDATA)
    { // minimal 1 sampel baru di siklus ini, dan movAV udah kelar
      siklusKirim();
      tidurSekarang();
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
//=====================================================================

//===========================MOVING AVERAGE==============================
void movingAVERAGE(void *parameters)
{
  bool buzzerNYALA = false;
  while (1)
  {
    if (newDATA) // moving average jalan kalo ada data baru masuk
    {
      total = total - sensorVALUE[readINDEX];
      sensorVALUE[readINDEX] = waterLEVEL;
      total = total + waterLEVEL;
      readINDEX = (readINDEX + 1) % window;

      // bagi dengan jumlah slot yang terisi, tidak selalu 5
      if (sampleCOUNT < window)
      {
        sampleCOUNT++;
      }
      average = total / sampleCOUNT;

      bool alarmAktif = (average >= ambangALARM);
      if (alarmAktif && !buzzerNYALA)
      {
        tone(buzzerPIN, 2700);
        buzzerNYALA = true;
      }
      else if (buzzerNYALA && !alarmAktif)
      {
        noTone(buzzerPIN);
        buzzerNYALA = false;
      }

      bufferSIMPAN(waterLEVEL, average, sensorTIMESTAMP.c_str(), alarmAktif);
      sampelSiklus = sampelSiklus + 1;

      Serial.print("Rerata data sensor: ");
      Serial.println(average);
      newDATA = false; // balikin newDATA ke false
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
//-=================================================================

//========================virtual sensor========================
void sensorVIRTUAL(void *parameters)
{
  TickType_t lastWAKE = xTaskGetTickCount();
  while (1)
  {
    if (Serial.available() > 0)
    {
      String jsonStr = Serial.readStringUntil('\n'); // tetap dibaca biar buffer serial ga numpuk

      if (!tidur) // pas lagi tidur, data feeder dibuang
      {
        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, jsonStr);

        // validasi dulu, biar potongan serial / data kosong ga ikut masuk average
        if (!error && doc["water_level"].is<float>() && doc["timestamp"].is<const char *>())
        {
          waterLEVEL = doc["water_level"];
          sensorTIMESTAMP = doc["timestamp"].as<String>();
          const char *scenario = doc["scenario"] | "-";
          newDATA = true; // ada data baru yang masukkkkk

          Serial.print("Timestamp: ");
          Serial.print(sensorTIMESTAMP);
          Serial.print(" | Tinggi Air: ");
          Serial.print(waterLEVEL);
          Serial.print(" m | Status: ");
          Serial.println(scenario);
        }
        else
        {
          Serial.println("nda connect"); // sesuai keterangan
        }
      }
    }
    vTaskDelayUntil(&lastWAKE, pdMS_TO_TICKS(50));
  }
}
//============================================================

//===========================setup================================
void setup()
{
  Serial.begin(115200);
  vTaskDelay(pdMS_TO_TICKS(500));

  pinMode(buzzerPIN, OUTPUT);
  digitalWrite(buzzerPIN, LOW);

  bufMutex = xSemaphoreCreateMutex();

  esp_sleep_wakeup_cause_t alasanBANGUN = esp_sleep_get_wakeup_cause();

  switch (alasanBANGUN)
  {
  case ESP_SLEEP_WAKEUP_EXT0:
    Serial.println("Wakeup caused by external signal using RTC_IO");
    break;
  case ESP_SLEEP_WAKEUP_EXT1:
    Serial.println("Wakeup caused by external signal using RTC_CNTL");
    break;
  case ESP_SLEEP_WAKEUP_TIMER:
    Serial.println("Wakeup caused by timer");
    break;
  case ESP_SLEEP_WAKEUP_TOUCHPAD:
    Serial.println("Wakeup caused by touchpad");
    break;
  case ESP_SLEEP_WAKEUP_ULP:
    Serial.println("Wakeup caused by ULP program");
    break;
  default:
    Serial.printf("Wakeup was not caused by deep sleep: %d\r\n", alasanBANGUN);
    break;
  }

  // BARU: WiFi ga ditunggu di sini. Task sensor + movAV + alarm harus jalan
  // walau WiFi mati. Task MQTT yang nunggu WiFi.
  Serial.println("Hubungkan ke WiiFi (ga ditunggu)");
  WiFi.begin(ssid, pass);

  mqttClient.setServer(mqttSERVER, mqttPORT);
  mqttClient.setKeepAlive(60);     // kirim ping tiap 60 detik
  mqttClient.setSocketTimeout(30); // tunggu balasan broker maks 30 detik
  mqttClient.setBufferSize(512);
  mqttClient.setCallback(onMQTTmessage);

  tMulai = millis();

  xTaskCreatePinnedToCore(
      sensorVIRTUAL,
      "sensor virtual",
      4096,
      NULL,
      3,
      NULL,
      1);

  xTaskCreatePinnedToCore(
      movingAVERAGE,
      "moving average",
      2048,
      NULL,
      2,
      NULL,
      1);

  xTaskCreatePinnedToCore(
      MQTTpublish,
      "mqtt publish",
      6144, // naik dari 4096 karena ada printf + callback
      NULL,
      1,
      NULL,
      1);
}

//----------------------loop-----------------------
void loop()
{
  vTaskDelete(NULL); // ga kepake, hapus aja
}
