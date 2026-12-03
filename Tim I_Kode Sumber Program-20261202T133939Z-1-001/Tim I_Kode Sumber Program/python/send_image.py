# send_image.py
# Port COM dan nama gambar sudah ditentukan di dalam kode
# Penggunaan: python send_image.py

import os
import time
import math
import zlib
import struct
import serial

# ==============================
# KONFIGURASI PENGIRIMAN
# ==============================

SERIAL_PORT = "COM4"
BAUD_RATE = 115200

IMAGE_PATH = "Responsi.jpg"

# ==============================
# KONFIGURASI PROTOKOL
# ==============================

SOF1 = 0xAA
SOF2 = 0x55

PKT_START = 0x01
PKT_DATA  = 0x02
PKT_END   = 0x03
PKT_ACK   = 0x06

CHUNK_SIZE = 180
ACK_TIMEOUT = 1.2
MAX_RETRIES = 10


def calc_crc16(data: bytes) -> int:
    crc = 0xFFFF

    for b in data:
        crc ^= (b << 8)

        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF

    return crc


def build_frame(pkt_type: int, seq: int, payload: bytes = b"") -> bytes:
    header = struct.pack(">BHB", pkt_type, seq, len(payload))
    body = header + payload
    crc = calc_crc16(body)

    return bytes([SOF1, SOF2]) + body + struct.pack(">H", crc)


def wait_for_ack(ser: serial.Serial, expected_seq: int, timeout: float) -> bool:
    deadline = time.time() + timeout
    state = 0
    raw = bytearray()

    while time.time() < deadline:
        b_arr = ser.read(1)

        if not b_arr:
            continue

        b = b_arr[0]

        if state == 0:
            if b == SOF1:
                state = 1

        elif state == 1:
            if b == SOF2:
                raw.clear()
                state = 2
            elif b != SOF1:
                state = 0

        elif state == 2:
            raw.append(b)

            if len(raw) == 4:
                p_len = raw[3]

                if p_len > CHUNK_SIZE:
                    state = 0
                else:
                    expected_len = 4 + p_len + 2
                    state = 3

        elif state == 3:
            raw.append(b)

            if len(raw) == expected_len:
                p_len = raw[3]

                rx_crc = (raw[4 + p_len] << 8) | raw[5 + p_len]
                calc = calc_crc16(bytes(raw[:4 + p_len]))

                state = 0

                if rx_crc == calc and raw[0] == PKT_ACK:
                    ack_seq = (raw[1] << 8) | raw[2]

                    if ack_seq == expected_seq:
                        return True

    return False


def send_with_ack(ser: serial.Serial, pkt_type: int, seq: int, payload: bytes = b"") -> bool:
    frame = build_frame(pkt_type, seq, payload)

    for attempt in range(1, MAX_RETRIES + 1):
        ser.reset_input_buffer()
        ser.write(frame)
        ser.flush()

        if wait_for_ack(ser, seq, ACK_TIMEOUT):
            return True

        print(f"  [!] Timeout ACK seq={seq} (coba ulang {attempt}/{MAX_RETRIES})...")

    return False


def main():

    # Periksa file gambar
    if not os.path.isfile(IMAGE_PATH):
        print(f"[ERROR] File gambar tidak ditemukan: {IMAGE_PATH}")
        return

    # Baca gambar
    with open(IMAGE_PATH, "rb") as f:
        data = f.read()

    total_size = len(data)
    total_chunks = math.ceil(total_size / CHUNK_SIZE)
    file_crc = zlib.crc32(data) & 0xFFFFFFFF

    fname = os.path.basename(IMAGE_PATH).encode("utf-8")[:64]

    print("=" * 45)
    print("       PROGRAM PENGIRIMAN GAMBAR LoRa")
    print("=" * 45)

    print(f"[TX] File       : {IMAGE_PATH}")
    print(f"[TX] Ukuran     : {total_size} byte")
    print(f"[TX] Total chunk: {total_chunks}")
    print(f"[TX] CRC32      : 0x{file_crc:08X}")
    print(f"[TX] Port       : {SERIAL_PORT}")
    print(f"[TX] Baud rate  : {BAUD_RATE}")

    print(f"\n[TX] Membuka port {SERIAL_PORT}...")

    try:
        ser = serial.Serial(
            SERIAL_PORT,
            BAUD_RATE,
            timeout=0.05
        )

    except serial.SerialException as e:
        print(f"[ERROR] Tidak dapat membuka port {SERIAL_PORT}")
        print(e)
        return

    try:
        time.sleep(2.0)
        ser.reset_input_buffer()

        t_start = time.time()

        # 1. Kirim START
        start_payload = struct.pack(
            ">IHI",
            total_size,
            total_chunks,
            file_crc
        ) + fname

        print("\n[TX] Mengirim START...")

        if not send_with_ack(ser, PKT_START, 0, start_payload):
            print("[ERROR] Gagal menerima ACK START. Cek ESP32 Gateway & LoRa.")
            return

        print("[TX] START berhasil!")

        # 2. Kirim DATA
        for seq in range(total_chunks):

            chunk = data[
                seq * CHUNK_SIZE:
                (seq + 1) * CHUNK_SIZE
            ]

            if not send_with_ack(ser, PKT_DATA, seq, chunk):
                print(f"\n[ERROR] Gagal pada chunk #{seq}.")
                return

            if (seq + 1) % 10 == 0 or (seq + 1) == total_chunks:
                pct = (seq + 1) / total_chunks * 100
                elapsed = time.time() - t_start

                print(
                    f"[TX] Progres: {seq + 1}/{total_chunks} "
                    f"({pct:.1f}%) | {elapsed:.1f} detik"
                )

        # 3. Kirim END
        print("\n[TX] Mengirim END...")

        if not send_with_ack(ser, PKT_END, 0xFFFF, b""):
            print("[ERROR] Gagal menerima ACK END.")
            return

        # 4. Selesai
        total_time = time.time() - t_start

        speed = (
            (total_size / 1024.0) / total_time
            if total_time > 0 else 0
        )

        print("\n" + "=" * 45)
        print("[SUKSES] Pengiriman gambar selesai!")
        print(f"Total waktu : {total_time:.2f} detik")
        print(f"Kecepatan   : {speed:.2f} KB/s")
        print("=" * 45)

    finally:
        ser.close()


if __name__ == "__main__":
    main()