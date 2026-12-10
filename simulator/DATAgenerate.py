
import time
import math
import random
import json
from datetime import datetime
import serial
import msvcrt

# ==========================================KONFIGURASI SIMULATOR==========================================
BASE_LEVEL = 100.0       # cm
NOISE_LEVEL = 3.0        # cm
SPIKE_HEIGHT = 15.0      # cm

INTERVAL_SECONDS = 1
TOTAL_SAMPLES = 60

# ==========================================PORT SERIAL==========================================
WOKWI_SERIAL_URL = "rfc2217://localhost:4000"
BAUD_RATE = 115200

print("-----------------------------------------")
print("Starting Water Level Virtual Sensor")
print("-----------------------------------------")

print("Menghubungkan ke Wokwi VS Code...")
ser = serial.serial_for_url(
    WOKWI_SERIAL_URL,
    baudrate=BAUD_RATE,
    timeout=1
)
print("Terhubung ke Wokwi!")


# ==========================================GENERATE DATA==========================================
def simulate_water_level(minute):

    if minute < 10:
        # NORMAL: fluktuasi di bawah 120 cm
        scenario = "NORMAL"
        water_level = BASE_LEVEL + (5 * math.sin(minute / 2))

    elif minute < 30:
        # RISING: naik bertahap menuju SIAGA
        scenario = "RISING"
        elapsed = minute - 10
        water_level = BASE_LEVEL + (3.5 * elapsed)

    else:
        # Kembali ke NORMAL
        scenario = "NORMAL"
        water_level = BASE_LEVEL + (3 * math.sin(minute))

    # TEMPORARY SPIKE pada menit ke-40 dan 50
    if minute in [40, 50]:
        scenario = "TEMPORARY_SPIKE"
        water_level += SPIKE_HEIGHT

    return water_level, scenario


# ==========================================SIMULASI BACA SENSOR==========================================
def generate_sensor_reading(true_level):
    noise = random.gauss(0, NOISE_LEVEL)
    raw_reading = true_level + noise
    return max(0, raw_reading)


# ==========================================SIMULASI EVENT BANJIR==========================================
def eventFLOOD():

    for event_step in range(15):

        if event_step < 10:
            # PEAK: naik sampai sekitar 255 cm
            scenario = "PEAK"
            water_level = 210.0 + (15.0 * event_step)

        else:
            # FALLING: air mulai surut
            scenario = "FALLING"
            elapsed = event_step - 10
            water_level = 255.0 - (15.0 * elapsed)

        yield water_level, scenario


# ==========================================KIRIM DATA KE ESP32==========================================
def send_sensor_data(raw_level, scenario, minute=None):

    payload = {
        "device_id": "sensor01",
        "timestamp": datetime.now().isoformat(timespec="seconds"),
        "scenario": scenario,
        "water_level": round(raw_level, 2)
    }

    if minute is not None:
        payload["minute"] = minute

    message = json.dumps(payload) + "\n"
    ser.write(message.encode("utf-8"))

    print(
        f"{scenario:17} | "
        f"Water Level: {raw_level:.2f} cm | "
        f"Sent to MCU"
    )


# ==========================================MAIN==========================================
try:
    while True:

        for minute in range(TOTAL_SAMPLES):

            true_level, scenario = simulate_water_level(minute)
            raw_level = generate_sensor_reading(true_level)

            if msvcrt.kbhit():

                tombol = msvcrt.getch().decode(
                    "utf-8",
                    errors="ignore"
                ).upper()

                if tombol == "E":

                    print("\n!!! FLOOD EVENT ACTIVATED !!!")

                    for true_level, scenario in eventFLOOD():

                        raw_level = generate_sensor_reading(
                            true_level
                        )

                        send_sensor_data(
                            raw_level,
                            scenario
                        )

                        time.sleep(INTERVAL_SECONDS)

                    continue

            send_sensor_data(
                raw_level,
                scenario,
                minute
            )

            time.sleep(INTERVAL_SECONDS)

except KeyboardInterrupt:
    print("\nSimulasi dihentikan oleh user.")

finally:
    ser.close()
    print("Koneksi Serial ke Wokwi ditutup.")

