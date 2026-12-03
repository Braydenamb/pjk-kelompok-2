# receive_image.py
# Status: TIDAK ADA PERUBAHAN
# Penggunaan: python receive_image.py

import os
import json
import zlib
import struct
import paho.mqtt.client as mqtt

MQTT_BROKER = "127.0.0.1"
MQTT_PORT   = 1883

TOPIC_META  = "lora/image/meta"
TOPIC_CHUNK = "lora/image/chunk"
TOPIC_END   = "lora/image/end"

state = {
    "meta": None,
    "chunks": {}
}

def on_connect(client, userdata, flags, rc):
    if rc == 0:
        print(f"[RX] Terhubung ke MQTT Broker {MQTT_BROKER}:{MQTT_PORT}")
        client.subscribe([(TOPIC_META, 0), (TOPIC_CHUNK, 0), (TOPIC_END, 0)])
        print("[RX] Menunggu gambar masuk dari ESP32 Gateway...")
    else:
        print(f"[RX] Gagal terhubung ke MQTT Broker (rc={rc})")

def on_message(client, userdata, msg):
    if msg.topic == TOPIC_META:
        meta = json.loads(msg.payload.decode("utf-8"))
        state["meta"] = meta
        state["chunks"] = {}
        print(f"\n[RX] Menerima file baru: {meta['name']} ({meta['size']} byte, {meta['chunks']} chunk)")

    elif msg.topic == TOPIC_CHUNK:
        if state["meta"] is None or len(msg.payload) < 2:
            return
        seq = struct.unpack(">H", msg.payload[:2])[0]
        chunk_data = msg.payload[2:]
        state["chunks"][seq] = chunk_data

        total = state["meta"]["chunks"]
        done = len(state["chunks"])
        if done % 20 == 0 or done == total:
            pct = done / total * 100
            print(f"[RX] Terkumpul: {done}/{total} chunk ({pct:.1f}%)")

    elif msg.topic == TOPIC_END:
        meta = state["meta"]
        if meta is None:
            return

        total = meta["chunks"]
        missing = [i for i in range(total) if i not in state["chunks"]]
        if missing:
            print(f"[ERROR] Ada {len(missing)} chunk hilang! Tidak dapat menyusun gambar.")
            return

        full_data = b"".join(state["chunks"][i] for i in range(total))
        calc_crc = zlib.crc32(full_data) & 0xFFFFFFFF

        if calc_crc == meta["crc"]:
            out_name = "received_" + os.path.basename(meta["name"])
            with open(out_name, "wb") as f:
                f.write(full_data)
            print(f"[SUKSES] CRC32 COCOK! Gambar disimpan sebagai: {os.path.abspath(out_name)}\n")
        else:
            print(f"[ERROR] CRC32 tidak cocok! (Harapan: {meta['crc']}, Hitung: {calc_crc})")

def main():
    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION1)
    except AttributeError:
        client = mqtt.Client()

    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(MQTT_BROKER, MQTT_PORT, 60)
    client.loop_forever()

if __name__ == "__main__":
    main()
