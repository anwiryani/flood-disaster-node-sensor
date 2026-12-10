#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <PubSubClient.h>

#define uS_TO_S_FACTOR 1000000ULL

int buzzerPIN = 14;

//=================conf dll===================================
const char *ssid = "Wokwi-GUEST";
const char *pass = "";
const char *mqttSERVER = "test.mosquitto.org";
const uint16_t mqttPORT = 1883;
const char *clientID = "xxxxxxxxx";
const char *topicSENSOR = "ews_itdisaster_2023/sensor/data";

//==============================variabel dll=============================
const int window = 5;
RTC_DATA_ATTR float sensorVALUE[window]; // agar progress movAV
RTC_DATA_ATTR int readINDEX = 0;         // ga ilang pas deep sleep
RTC_DATA_ATTR float total = 0;
RTC_DATA_ATTR int lamaTIDUR = 60; // satuan detik, lama tidu
String sensorTIMESTAMP;
float average;
float waterLEVEL;

typedef struct
{ // make struct agar ketiganya bisa masuk buffer
  float rerata;
  float mukaAIR;
  char timestamp[20];
} dataNODE;

bool newDATA = false; // flag data baru masuk

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

//==========================rtc ram======================================
RTC_DATA_ATTR int dataLOG = 0;
const int maxLOG = 140; // ukuran aman memori sebagai buffer (140 x 28)
RTC_DATA_ATTR dataNODE sensing[maxLOG];

//===========================MQTT connection + publish==========================
void MQTTpublish(void *parameters)
{
  bool suksess = false;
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
        Serial.print(mqttClient.state());
        vTaskDelay(pdMS_TO_TICKS(3000));
        continue;
      }
    }

    mqttClient.loop();

    if (average >= 180) // ini agar rentang waktu tidur bisa menyesuaikan kondisi
    {
      lamaTIDUR = 30;
    }
    else if (average >= 120)
    {
      lamaTIDUR = 40;
    }
    else
    {
      lamaTIDUR = 60;
    }

    if (dataLOG >= 1 && !newDATA)
    { // mencegah ngirim data kosong dan saat movAV belum kelar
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

        suksess = mqttClient.publish(topicSENSOR, jsonBUFFER);
      }

      if (suksess)
      {
        Serial.println("berhasil yeay!");
        memset(sensing, 0, sizeof(sensing)); // timpa semua isi  sensing dengan 0
        dataLOG = 0;                         // reset index array

        // ini adalah rangkaian proses sebelum bobok
        mqttClient.disconnect();
        Serial.println("mqt dimatikan");
        Serial.flush();
        esp_deep_sleep_start(); // tidurrrr
      }
      else
      {
        Serial.println("gagal omg!!");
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
      total = total + sensorVALUE[readINDEX];
      readINDEX++;

      if (readINDEX >= window)
      {
        readINDEX = 0;
      }

      average = total / window;

      sensorTIMESTAMP.toCharArray(sensing[dataLOG].timestamp, 20); // masuk buffer
      sensing[dataLOG].mukaAIR = waterLEVEL;
      sensing[dataLOG].rerata = average;

      Serial.print("Rerata data sensor: ");
      Serial.println(average);
      dataLOG++;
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
      String jsonStr = Serial.readStringUntil('\n');

      JsonDocument doc;
      DeserializationError error = deserializeJson(doc, jsonStr);

      if (!error)
      {
        waterLEVEL = doc["water_level"];
        sensorTIMESTAMP = doc["timestamp"].as<String>();
        const char *scenario = doc["scenario"];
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
        Serial.print("nda connect"); // sesuai keterangan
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
  vTaskDelay(500 / portTICK_PERIOD_MS);

  pinMode(buzzerPIN, OUTPUT);

  Serial.println("Hubungkan ke WiiFi");
  WiFi.begin(ssid, pass);
  while (WiFi.status() != WL_CONNECTED)
  {
    delay(100);
    Serial.print(".");
  }
  Serial.println("WiFi terhubung");

  mqttClient.setServer(mqttSERVER, mqttPORT);

  esp_sleep_wakeup_cause_t alasanBANGUN;
  alasanBANGUN = esp_sleep_get_wakeup_cause();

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

//----------------------loop----------------------- hehe nda kepake
void loop()
{
}
