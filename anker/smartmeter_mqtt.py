#!/usr/bin/env python3
"""
Anker SOLIX Smart Meter Gen 2 (single phase)  ->  MQTT bridge (local Modbus TCP, no cloud, read-only)

Runs alongside anker-mqtt-gateway (which handles the Solarbank). It is an extra grid sensor, so its readings can be
compared with other sensors (e.g. the Tasmota mains monitor) and shown on the CYD.

Install:   pip install pymodbus paho-mqtt
Prepare:   Anker app > the meter > Settings > Third-Party Control Settings > enable "Modbus TCP".

Usage:
  python3 smartmeter_mqtt.py --meter-ip 192.168.1.132 --scan    # dump the registers to check addresses and scaling
  python3 smartmeter_mqtt.py --meter-ip 192.168.1.132           # run the bridge

Published topics (default prefix "ankermeter"):
  ankermeter/total_power   W    (+ = import from the grid, - = export; --invert flips it)
  ankermeter/phase1_power  W
  ankermeter/voltage       V    (scale UNCONFIRMED, check with --scan)
  ankermeter/current       A    (scale UNCONFIRMED, check with --scan)
  ankermeter/import_kwh    kWh  (the meter's lifetime import counter)
  ankermeter/export_kwh    kWh  (the meter's lifetime export counter)
  ankermeter/state         JSON with all values
  ankermeter/status        online / offline (retained, last-will)
Measurements are published without the retain flag, so a stopped bridge never leaves an old reading behind.

NOTE: the register addresses are from published community / Anker material and have NOT been confirmed on this
meter: total power 10644 (INT32 W, + = import) and the counters 10656 / 10664 (UINT32, 0.1 kWh) are reported by
several users; the per-phase block 10632..10643 is from Anker's X1 protocol PDF and its voltage / current scaling
is a guess. Check with --scan against the Anker app, and correct any entry with --regmap (a JSON file with the
same keys, e.g. {"voltage": {"scale": 0.01}}).
"""
import argparse
import json
import logging
import signal
import sys
import time

import paho.mqtt.client as mqtt
from pymodbus.client import ModbusTcpClient

log = logging.getLogger("smartmeter")

REGISTERS = {
    "total_power":  {"addr": 10644, "type": "int32",  "scale": 1,    "unit": "W"},
    "phase1_power": {"addr": 10638, "type": "int32",  "scale": 1,    "unit": "W"},
    "voltage":      {"addr": 10632, "type": "uint16", "scale": 0.1,  "unit": "V"},     # scale unconfirmed
    "current":      {"addr": 10635, "type": "int16",  "scale": 0.01, "unit": "A"},     # scale unconfirmed
    "import_kwh":   {"addr": 10656, "type": "uint32", "scale": 0.1,  "unit": "kWh"},
    "export_kwh":   {"addr": 10664, "type": "uint32", "scale": 0.1,  "unit": "kWh"},
}
POWER_KEYS = ("total_power", "phase1_power")      # sign flipped by --invert
BLOCK = (10620, 10665)                            # one read (inclusive) covering every register above
SCAN_RANGE = (10620, 10710)                       # --scan: model, type, status, per-phase values, energy, firmware, serial


def read_regs(client, start, end, unit_id):
    """Read input registers start..end inclusive; works with pymodbus 3.x (device_id / slave keyword)."""
    count = end - start + 1
    try:
        rr = client.read_input_registers(start, count=count, device_id=unit_id)
    except TypeError:
        rr = client.read_input_registers(start, count=count, slave=unit_id)
    if rr.isError():
        raise IOError(f"Modbus error reading input {start} x{count}: {rr}")
    return rr.registers


def decode(regs, typ, word_order):
    if typ == "uint16":
        return regs[0]
    if typ == "int16":
        return regs[0] - 0x10000 if regs[0] >= 0x8000 else regs[0]
    hi, lo = (regs[0], regs[1]) if word_order == "big" else (regs[1], regs[0])
    val = (hi << 16) | lo
    if typ == "int32" and val >= 0x80000000:
        val -= 0x100000000
    return val


def poll(client, regmap, unit_id, word_order, invert):
    start, end = BLOCK
    regs = read_regs(client, start, end, unit_id)
    log.debug("raw registers %d..%d: %s", start, end, regs)
    out = {}
    for name, r in regmap.items():
        try:
            count = 2 if r["type"] in ("int32", "uint32") else 1
            i = r["addr"] - start
            raw = decode(regs[i:i + count], r["type"], word_order)
            val = raw * r.get("scale", 1)
            if invert and name in POWER_KEYS:
                val = -val
            out[name] = round(val, 2) if isinstance(val, float) else val
        except Exception as exc:  # keep going if one register fails
            log.warning("%s: %s", name, exc)
    return out


def scan(client, unit_id):
    """Dump the non-zero registers so the addresses and scaling can be checked against the Anker app."""
    start, end = SCAN_RANGE
    print(f"=== input registers {start}-{end} ===")
    regs = read_regs(client, start, end, unit_id)
    for i, v in enumerate(regs):
        if v:
            s16 = v - 0x10000 if v >= 0x8000 else v
            print(f"{start + i:>6}: u16={v:<6} s16={s16}")
    print("\nTip: compare with the Anker app: the line voltage, the current and the power now. Power is INT32 "
          "(two registers, high word first); energy counters are UINT32 in 0.1 kWh.")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--meter-ip", required=True, help="Smart Meter IP (shown in the Anker app)")
    ap.add_argument("--meter-port", type=int, default=502)
    ap.add_argument("--unit-id", type=int, default=1)
    ap.add_argument("--word-order", choices=["big", "little"], default="big", help="32-bit register word order")
    ap.add_argument("--invert", action="store_true", help="flip the sign of the power (clamp fitted backwards)")
    ap.add_argument("--mqtt-host", default="192.168.1.250")
    ap.add_argument("--mqtt-port", type=int, default=1883)
    ap.add_argument("--mqtt-user")
    ap.add_argument("--mqtt-pass")
    ap.add_argument("--prefix", default="ankermeter", help="MQTT topic prefix")
    ap.add_argument("--interval", type=float, default=10, help="poll interval seconds")
    ap.add_argument("--regmap", help="JSON file overriding register entries (same keys as REGISTERS)")
    ap.add_argument("--scan", action="store_true", help="dump registers and exit")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")

    regmap = {k: dict(v) for k, v in REGISTERS.items()}
    if args.regmap:
        with open(args.regmap) as f:
            for k, v in json.load(f).items():
                if k in regmap:
                    regmap[k].update(v)

    modbus = ModbusTcpClient(args.meter_ip, port=args.meter_port, timeout=5)
    if args.scan:
        if not modbus.connect():
            sys.exit(f"Cannot connect to {args.meter_ip}:{args.meter_port} - is Modbus TCP enabled in the Anker app?")
        scan(modbus, args.unit_id)
        modbus.close()
        return

    mc = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="ankermeter-bridge")
    if args.mqtt_user:
        mc.username_pw_set(args.mqtt_user, args.mqtt_pass)
    status_topic = f"{args.prefix}/status"
    mc.will_set(status_topic, "offline", retain=True)
    mc.connect(args.mqtt_host, args.mqtt_port, keepalive=60)
    mc.loop_start()

    running = True
    online = False

    def stop(*_):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)

    while running:
        try:
            if not modbus.connected and not modbus.connect():
                raise ConnectionError(f"cannot connect to {args.meter_ip}:{args.meter_port}")
            data = poll(modbus, regmap, args.unit_id, args.word_order, args.invert)
            if not data:
                raise IOError("no data decoded")
            for k, v in data.items():
                mc.publish(f"{args.prefix}/{k}", v)                    # not retained
            mc.publish(f"{args.prefix}/state", json.dumps({**data, "ts": int(time.time())}))
            if not online:
                mc.publish(status_topic, "online", retain=True)
                online = True
            log.info("published %s", data)
        except Exception as exc:
            log.error("Poll failed: %s", exc)
            modbus.close()
            if online:
                mc.publish(status_topic, "offline", retain=True)
                online = False
        time.sleep(args.interval)

    mc.publish(status_topic, "offline", retain=True).wait_for_publish(2)
    mc.loop_stop()
    mc.disconnect()
    modbus.close()


if __name__ == "__main__":
    main()
