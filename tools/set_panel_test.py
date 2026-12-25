import asyncio
import json
import serial
import time

from bleak import BleakClient, BleakScanner

SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"

CMD_PING = 0x01
CMD_INFO = 0x02
CMD_CONFIG = 0x03
CMD_REBOOT = 0x06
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


def reset():
    s = serial.Serial("COM10", 115200, timeout=0.1)
    s.setDTR(False)
    s.setRTS(True)
    time.sleep(0.15)
    s.setRTS(False)
    time.sleep(1.5)
    s.close()


async def find_device(timeout_each=8, attempts=6):
    for _ in range(attempts):
        devices = await BleakScanner.discover(timeout=timeout_each, return_adv=True)
        for address, (device, adv) in devices.items():
            if (device.name or "").startswith("iDevice"):
                print("Found:", address, device.name, "rssi", adv.rssi)
                return device
        print("not found, retry ...")
    return None


class Link:
    def __init__(self, client):
        self.client = client
        self.queue = asyncio.Queue()
        self.fragments = {}

    async def start(self):
        await self.client.start_notify(TX, self._on_notify)

    def _on_notify(self, _, data):
        data = bytes(data)
        if len(data) >= 5 and data[0] == 0xF1:
            msg_id, seq, flags = data[1], data[2], data[3]
            frag = self.fragments.setdefault(msg_id, {})
            if flags & 1:
                frag.clear()
            frag[seq] = data[4:]
            if flags & 2:
                text = b"".join(frag[i] for i in sorted(frag)).decode("utf-8", "replace")
                del self.fragments[msg_id]
                print("RX(frag):", text)
                self.queue.put_nowait(json.loads(text))
            return
        text = data.decode("utf-8", "replace")
        print("RX:", text)
        try:
            self.queue.put_nowait(json.loads(text))
        except Exception:
            pass

    async def send(self, cmd, payload=b""):
        await self.client.write_gatt_char(RX, frame(cmd, payload), response=True)

    async def wait(self, pred, timeout=8.0):
        deadline = time.monotonic() + timeout
        while True:
            remain = deadline - time.monotonic()
            if remain <= 0:
                raise TimeoutError("wait timeout")
            obj = await asyncio.wait_for(self.queue.get(), timeout=remain)
            if pred(obj):
                return obj


async def main():
    reset()
    dev = await find_device()
    if not dev:
        print("No device")
        return

    c = BleakClient(dev)
    await c.connect()
    l = Link(c)
    await l.start()
    print("MTU:", getattr(c, "mtu_size", "?"))

    await l.send(CMD_PING)
    print("PING:", await l.wait(lambda o: o.get("event") == "pong", 5))

    await l.send(CMD_INFO)
    info = await l.wait(lambda o: o.get("device_id") and o.get("panel"), 6)
    print("BEFORE:", info["panel"])

    cfg = {"panel_id": 8}
    await l.send(CMD_CONFIG, json.dumps(cfg).encode())
    resp = await l.wait(lambda o: o.get("config") and "ok" in o, 8)
    print("SET PANEL:", resp)

    await l.send(CMD_REBOOT)
    print("REBOOT sent, waiting ...")
    try:
        await c.disconnect()
    except Exception:
        pass
    await asyncio.sleep(3)

    dev = await find_device()
    if not dev:
        print("Device did not advertise after reboot")
        return
    c = BleakClient(dev)
    await c.connect()
    l = Link(c)
    await l.start()
    print("Reconnected, MTU:", getattr(c, "mtu_size", "?"))

    await l.send(CMD_INFO)
    info = await l.wait(lambda o: o.get("device_id") and o.get("panel"), 6)
    print("AFTER:", info["panel"])

    print("Sending TEST_PATTERN for panel 2 ...")
    await l.send(CMD_TEST_PATTERN)
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        try:
            obj = await asyncio.wait_for(l.queue.get(), timeout=5)
            if obj.get("ok") is False:
                print("TEST failed:", obj)
                break
            if obj.get("event") == "display_done":
                print("TEST RESULT:", obj)
                break
            if obj.get("event") == "pong":
                print("BLE still alive")
        except asyncio.TimeoutError:
            print("still waiting, ping ...")
            await l.send(CMD_PING)

    try:
        await c.disconnect()
    except Exception:
        pass
    print("Done")


asyncio.run(main())
