import asyncio
import json
import serial
import sys
import time

from bleak import BleakClient, BleakScanner

SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"

CMD_PING = 0x01
CMD_INFO = 0x02
CMD_GET_CONFIG = 0x07
CMD_TEST_PATTERN = 0x08


def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def frame(cmd, payload=b""):
    c = crc16(payload)
    return bytes([0x45, 0x50, 0x01, cmd,
                  len(payload) & 0xFF, (len(payload) >> 8) & 0xFF,
                  c & 0xFF, c >> 8]) + payload


def reset_device():
    s = serial.Serial("COM10", 115200, timeout=0.1)
    s.setDTR(False)
    s.setRTS(True)
    time.sleep(0.15)
    s.setRTS(False)
    time.sleep(1.5)
    s.close()


async def main():
    if "--no-reset" in sys.argv:
        print("Skip serial reset (monitor owns COM10)")
    else:
        reset_device()
        print("Device reset, scanning ...")
    target = None
    for _ in range(4):
        devices = await BleakScanner.discover(timeout=6.0, return_adv=True)
        for address, (device, adv) in devices.items():
            if (device.name or "").startswith("iDevice"):
                target = device
                print("Found:", address, device.name, adv.rssi)
                break
        if target:
            break
        print("not found, retry ...")
    if not target:
        print("iDevice not found")
        return

    client = BleakClient(target)
    for attempt in range(3):
        try:
            await client.connect(timeout=30)
            break
        except Exception as exc:
            print("connect attempt failed:", exc)
            try:
                await client.disconnect()
            except Exception:
                pass
            await asyncio.sleep(2)
    if not client.is_connected:
        print("connect failed")
        return
    print("Connected, mtu:", getattr(client, "mtu_size", "?"))

    queue = asyncio.Queue()
    fragments = {}

    def on_notify(_, data):
        data = bytes(data)
        if len(data) >= 5 and data[0] == 0xF1:
            msg_id, seq, flags = data[1], data[2], data[3]
            frag = fragments.setdefault(msg_id, {})
            if flags & 1:
                frag.clear()
            frag[seq] = data[4:]
            if flags & 2:
                text = b"".join(frag[i] for i in sorted(frag)).decode("utf-8", "replace")
                del fragments[msg_id]
                print("RX(frag):", text)
                queue.put_nowait(json.loads(text))
            return
        text = data.decode("utf-8", "replace")
        print("RX:", text)
        try:
            queue.put_nowait(json.loads(text))
        except Exception:
            pass

    await client.start_notify(TX, on_notify)

    async def send_wait(cmd, payload=b"", pred=None, timeout=8.0):
        await client.write_gatt_char(RX, frame(cmd, payload), response=True)
        deadline = time.monotonic() + timeout
        while True:
            remain = deadline - time.monotonic()
            if remain <= 0:
                raise TimeoutError("response timeout")
            obj = await asyncio.wait_for(queue.get(), timeout=remain)
            if pred is None or pred(obj):
                return obj

    pong = await send_wait(CMD_PING, pred=lambda o: o.get("event") == "pong", timeout=4)
    print("PING:", pong)

    info = await send_wait(CMD_INFO, pred=lambda o: o.get("device_id") and o.get("panel"), timeout=6)
    print("INFO:", json.dumps(info, ensure_ascii=False))

    cfg = await send_wait(CMD_GET_CONFIG, pred=lambda o: "panel_id" in o, timeout=6)
    print("CONFIG:", json.dumps(cfg, ensure_ascii=False))

    print("Sending TEST_PATTERN ...")
    await client.write_gatt_char(RX, frame(CMD_TEST_PATTERN), response=True)
    deadline = time.monotonic() + 150
    while True:
        remain = deadline - time.monotonic()
        if remain <= 0:
            print("display_done timeout")
            break
        try:
            obj = await asyncio.wait_for(queue.get(), timeout=min(5.0, remain))
        except asyncio.TimeoutError:
            print("still waiting, is_connected=", client.is_connected, "ping ...")
            try:
                await client.write_gatt_char(RX, frame(CMD_PING), response=True)
            except Exception as exc:
                print("PING failed:", exc)
            continue
        if obj.get("ok") is False:
            print("TEST failed:", obj)
            break
        if obj.get("event") == "display_done":
            print("TEST RESULT:", obj)
            break
        if obj.get("event") == "pong":
            print("BLE still alive")

    await client.disconnect()
    print("Done")


asyncio.run(main())
