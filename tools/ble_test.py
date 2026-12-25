import asyncio
import json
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
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc & 0xFFFF


def make_frame(cmd, payload=b""):
    c = crc16(payload)
    return bytes([0x45, 0x50, 0x01, cmd,
                  len(payload) & 0xFF, (len(payload) >> 8) & 0xFF,
                  c & 0xFF, (c >> 8) & 0xFF]) + payload


async def main():
    print("Scanning BLE ...")
    found = await BleakScanner.discover(timeout=10.0, return_adv=True)
    target = None
    for device, adv in found.values():
        print("  ", device.address, device.name, adv.service_uuids)
        if (device.name or "").startswith("iDevice"):
            target = device
    if not target:
        print("No iDevice BLE device found")
        return

    print("Connecting to", target.address, target.name)
    client = BleakClient(target)
    await client.connect()
    print("Connected, mtu_size:", getattr(client, "mtu_size", "?"))

    queue = asyncio.Queue()
    fragments = {}

    def emit_bytes(data):
        if len(data) >= 5 and data[0] == 0xF1:
            msg_id, seq, flags = data[1], data[2], data[3]
            frag = fragments.setdefault(msg_id, {})
            if flags & 1:
                frag.clear()
            frag[seq] = data[4:]
            if flags & 2:
                assembled = b"".join(frag[i] for i in sorted(frag))
                del fragments[msg_id]
                text = assembled.decode("utf-8", "replace")
                print("RX(frag):", text)
                queue.put_nowait(json.loads(text))
            return
        text = data.decode("utf-8", "replace")
        print("RX:", text)
        try:
            queue.put_nowait(json.loads(text))
        except Exception:
            pass

    def on_notify(_, data):
        emit_bytes(bytes(data))

    await client.start_notify(TX, on_notify)

    async def send(cmd, payload=b"", predicate=None, timeout=10.0):
        deadline = time.monotonic() + timeout
        await client.write_gatt_char(RX, make_frame(cmd, payload), response=True)
        while True:
            remain = deadline - time.monotonic()
            if remain <= 0:
                raise TimeoutError("timeout waiting for response")
            obj = await asyncio.wait_for(queue.get(), timeout=remain)
            if predicate is None or predicate(obj):
                return obj

    pong = await send(CMD_PING, predicate=lambda o: o.get("event") == "pong", timeout=5)
    print("PING OK, MTU =", pong.get("mtu"))

    info = await send(CMD_INFO, predicate=lambda o: o.get("device_id") and o.get("panel"), timeout=5)
    print("INFO:", json.dumps(info, ensure_ascii=False))

    cfg = await send(CMD_GET_CONFIG, predicate=lambda o: "panel_id" in o, timeout=5)
    print("CONFIG:", json.dumps(cfg, ensure_ascii=False))

    print("Sending test pattern (black/white/red bars) ...")
    await client.write_gatt_char(RX, make_frame(CMD_TEST_PATTERN), response=True)
    deadline = time.monotonic() + 120
    while True:
        remain = deadline - time.monotonic()
        if remain <= 0:
            print("No display_done within 120s")
            break
        obj = await asyncio.wait_for(queue.get(), timeout=remain)
        if obj.get("ok") is False:
            print("TEST FAILED:", obj)
            break
        if obj.get("event") == "display_done":
            print("DISPLAY DONE:", obj)
            break

    await client.disconnect()
    print("Done")


asyncio.run(main())
