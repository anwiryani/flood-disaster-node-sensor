#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <PubSubClient.h>

#define uS_TO_S_FACTOR 1000000ULL

// 1 = "tidur pura-pura"
// 0 = deep sleep asli
#define SIM_MODE 1
#define SIM_SPEEDUP 1 // 3 = durasi tidur pura-pura 3x lebih cepat

int buzzerPIN = 14;

//=================conf dll===================================
const char *ssid = "Wokwi-GUEST";
const char *pass = "";
const char *mqttSERVER = "test.mosquitto.org";
const uint16_t mqttPORT = 1883;
const char *clientID = "esp32NODE_ews_itdisaster_2023";
const char *topicSENSOR = "ews_itdisaster_2023/sensor/data";

//==============================variabel dll=============================
const int window = 5;
RTC_DATA_ATTR float sensorVALUE[window]; // agar progress movAV
RTC_DATA_ATTR int readINDEX = 0;         // ga ilang pas deep sleep
RTC_DATA_ATTR float total = 0;
RTC_DATA_ATTR int sampleCOUNT = 0; // jumlah slot window yang udah keisi (maks = window)
RTC_DATA_ATTR int lamaTIDUR = 60;  // satuan detik, lama tidur
String sensorTIMESTAMP;
float average = 0;
float waterLEVEL = 0;

typedef struct
{ // make struct agar ketiganya bisa masuk buffer
  float rerata;
  float mukaAIR;
  char timestamp[20];
} dataNODE;

volatile bool newDATA = false; // flag data baru masuk
volatile bool tidur = false;   // true = lagi proses kirim/tidur, data feeder dibuang

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

//==========================rtc ram======================================
RTC_DATA_ATTR int dataLOG = 0;
const int maxLOG = 140; // ukuran aman memori sebagai buffer (140 x 28)
RTC_DATA_ATTR dataNODE sensing[maxLOG];

//===========================durasi tidur================================
// pakai nilai yang lebih besar antara rerata dan data mentah,
// biar lonjakan tiba-tiba tetap bikin interval kirim jadi lebih rapat
int hitungTidur(float rerata, float mentah)
{
  float acuan = (rerata > mentah) ? rerata : mentah;
  if (acuan >= 180)
    return 30;
  if (acuan >= 120)
    return 40;
  return 60;
}

//===========================MQTT connection + publish==========================
void MQTTpublish(void *parameters)
{
  while (1)
  {
    while (!mqttClient.connected())
    {
      Serial.println("connecting to MQTT...");
      if (mqttClient.connect(clientID))
      {
        Serial.println(" connected!");
      }
      else
      {
        Serial.print("failed, rc = ");
        Serial.println(mqttClient.state());
        vTaskDelay(pdMS_TO_TICKS(3000));
      }
    }

    mqttClient.loop();

    if (dataLOG >= 1 && !newDATA)
    {               // mencegah ngirim data kosong dan saat movAV belum kelar
      tidur = true; // mulai sekarang data baru dari feeder dibuang, biar buffer ga berubah pas dikirim

      bool semuaSukses = true;
      for (int i = dataLOG - 1; i >= 0; i--)
      { // prioritaskan data terbaru
        JsonDocument doc;
        doc["device"] = clientID;
        doc["raw data"] = sensing[i].mukaAIR;
        doc["timestamp"] = sensing[i].timestamp;
        doc["average"] = sensing[i].rerata;

        char jsonBUFFER[256];
        serializeJson(doc, jsonBUFFER);
        mqttClient.loop();

        if (!mqttClient.publish(topicSENSOR, jsonBUFFER))
        {
          semuaSukses = false;
        }
      }

      if (semuaSukses)
      {
        Serial.println("berhasil yeay!");

        // durasi tidur ditentuin dari data terbaru, sebelum buffer dibersihin
        lamaTIDUR = hitungTidur(sensing[dataLOG - 1].rerata, sensing[dataLOG - 1].mukaAIR);

        memset(sensing, 0, sizeof(sensing)); // timpa semua isi sensing dengan 0
        dataLOG = 0;                         // reset index array

        // ini adalah rangkaian proses sebelum bobok
        mqttClient.disconnect();
        Serial.println("mqtt dimatikan");
        Serial.printf("tidur %d detik\r\n", lamaTIDUR);
        Serial.flush();

#if SIM_MODE
        // tidur pura-pura: chip tetap nyala, RTC variable tetap hidup
        vTaskDelay(pdMS_TO_TICKS(lamaTIDUR * 1000UL / SIM_SPEEDUP));
        Serial.println("bangun (simulasi)");
        tidur = false; // loop lanjut, MQTT connect lagi otomatis di atas
#else
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        esp_sleep_enable_timer_wakeup((uint64_t)lamaTIDUR * uS_TO_S_FACTOR);
        esp_deep_sleep_start(); // tidurrrr
#endif
      }
      else
      {
        Serial.println("gagal omg!!");
        tidur = false; // buka lagi biar data baru bisa masuk, coba kirim ulang sebentar lagi
        vTaskDelay(pdMS_TO_TICKS(1000));
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
//=====================================================================

//===========================MOVING AVERAGE==============================
void movingAVERAGE(void *parameters)
{
  while (1)
  {
    if (newDATA) // moving average jalan kalo ada data baru masuk
    {
      total = total - sensorVALUE[readINDEX];
      sensorVALUE[readINDEX] = waterLEVEL;
      total = total + waterLEVEL;
      readINDEX = (readINDEX + 1) % window;

      // bagi dengan jumlah slot yang beneran keisi, bukan selalu 5
      if (sampleCOUNT < window)
      {
        sampleCOUNT++;
      }
      average = total / sampleCOUNT;

      if (dataLOG < maxLOG) // jaga-jaga buffer penuh
      {
        sensorTIMESTAMP.toCharArray(sensing[dataLOG].timestamp, 20); // masuk buffer
        sensing[dataLOG].mukaAIR = waterLEVEL;
        sensing[dataLOG].rerata = average;
        dataLOG++;
      }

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

      if (!tidur) // pas lagi kirim/tidur, data feeder dibuang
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

  Serial.println("Hubungkan ke WiiFi");
  WiFi.begin(ssid, pass);
  while (WiFi.status() != WL_CONNECTED)
  {
    delay(100);
    Serial.print(".");
  }
  Serial.println("WiFi terhubung");

  mqttClient.setServer(mqttSERVER, mqttPORT);
  mqttClient.setBufferSize(512); // default 256, dibesarin biar aman buat JSON + topic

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
      4096,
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
