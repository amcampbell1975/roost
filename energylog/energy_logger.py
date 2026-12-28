#!/usr/bin/env python3
"""
Energy audit logger: records MQTT messages to a daily CSV so the house total (grid import) can be compared with
the ASHP, the battery charging and everything else.

It subscribes to (change with --topic, repeatable):
    midea/#          heat pump: power_mode, current, voltage, power_input_kw, dhw_power_kw, compressor frequency,
                     actual_mode, status_bits, tank / outside temperatures, and the cumulative energy counters
                     (midea/total_electric_energy_kwh, midea/dhw_electric_energy_kwh,
                     midea/heating_electric_energy_kwh and midea/raw/143..177)
    ankermeter/#     Anker smart meter: total_power, import_kwh, export_kwh
    anker/#          Anker battery / gateway topics (battery SoC and power)
    tele/+/SENSOR    every Tasmota device (grid check meter, plugs, tank probes), the full JSON
    roost/#          anything the old roost.py still publishes (plug and immersion power / energy)

Output: <out-dir>/energy_log_YYYY-MM-DD.csv (local date, a new file at midnight) with the columns
    time,epoch,topic,payload
The file is flushed after every line, so a power cut loses nothing that was already logged.

To keep the file small a topic is written when its payload has changed and at least --min-interval seconds
(default 10) have passed since it was last written, and in any case every --heartbeat seconds (default 60),
so a steady value still appears once a minute.

Run:  python3 energy_logger.py --mqtt-host 192.168.1.250
"""
import argparse
import csv
import datetime
import os
import signal
import sys
import time

DEFAULT_TOPICS = ["midea/#", "ankermeter/#", "anker/#", "tele/+/SENSOR", "roost/#"]


class Throttle:
    """Decides which messages are written: changed payloads at most every min_interval s, plus a heartbeat."""

    def __init__(self, min_interval, heartbeat):
        self.min_interval = min_interval
        self.heartbeat = heartbeat
        self.last = {}                  # topic -> (payload, time written)

    def should_log(self, topic, payload, now):
        previous = self.last.get(topic)
        if previous is None:
            write = True
        else:
            last_payload, last_time = previous
            age = now - last_time
            write = (payload != last_payload and age >= self.min_interval) or age >= self.heartbeat
        if write:
            self.last[topic] = (payload, now)
        return write


class DailyCsv:
    """Appends rows to energy_log_<local date>.csv, starting a new file when the date changes."""

    def __init__(self, out_dir):
        self.out_dir = out_dir
        self.day = None
        self.file = None
        self.writer = None
        os.makedirs(out_dir, exist_ok=True)

    def _open(self, day):
        self.close()
        path = os.path.join(self.out_dir, "energy_log_%s.csv" % day)
        new = not os.path.exists(path) or os.path.getsize(path) == 0
        self.file = open(path, "a", newline="", encoding="utf-8")
        self.writer = csv.writer(self.file)
        if new:
            self.writer.writerow(["time", "epoch", "topic", "payload"])
        self.day = day

    def write(self, epoch, topic, payload):
        local = datetime.datetime.fromtimestamp(epoch).astimezone()
        day = local.strftime("%Y-%m-%d")
        if day != self.day:
            self._open(day)
        self.writer.writerow([local.isoformat(timespec="seconds"), "%.1f" % epoch, topic, payload])
        self.file.flush()

    def close(self):
        if self.file:
            self.file.close()
            self.file = None


class EnergyLogger:
    def __init__(self, out_dir, min_interval, heartbeat):
        self.throttle = Throttle(min_interval, heartbeat)
        self.out = DailyCsv(out_dir)

    def handle(self, topic, raw_payload, now=None):
        """Called for every MQTT message. Returns True if a row was written."""
        now = time.time() if now is None else now
        payload = raw_payload.decode("utf-8", errors="replace").replace("\r", " ").replace("\n", " ").strip()
        if not self.throttle.should_log(topic, payload, now):
            return False
        self.out.write(now, topic, payload)
        return True


def make_client(mqtt):
    try:                                              # paho-mqtt 2.x
        return mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    except AttributeError:                            # paho-mqtt 1.x
        return mqtt.Client()


def main():
    parser = argparse.ArgumentParser(description="Log MQTT energy data to a daily CSV for analysis.")
    parser.add_argument("--mqtt-host", default="192.168.1.250")
    parser.add_argument("--mqtt-port", type=int, default=1883)
    parser.add_argument("--out-dir", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "logs"))
    parser.add_argument("--topic", action="append", help="topic filter to log (repeatable; default: %s)" % ", ".join(DEFAULT_TOPICS))
    parser.add_argument("--min-interval", type=float, default=10.0, help="seconds between writes of one changing topic")
    parser.add_argument("--heartbeat", type=float, default=60.0, help="write an unchanged topic at least this often")
    args = parser.parse_args()
    topics = args.topic or DEFAULT_TOPICS

    import paho.mqtt.client as mqtt
    logger = EnergyLogger(args.out_dir, args.min_interval, args.heartbeat)
    client = make_client(mqtt)

    def on_connect(client, userdata, *rest):          # same code for paho 1.x and 2.x signatures
        print("Connected to %s:%d, logging %s to %s" % (args.mqtt_host, args.mqtt_port, ", ".join(topics), args.out_dir), flush=True)
        for topic in topics:
            client.subscribe(topic)                   # subscribing here renews the subscriptions after a reconnect

    def on_message(client, userdata, msg):
        try:
            logger.handle(msg.topic, msg.payload)
        except OSError as e:
            print("Could not write the log: %s" % e, file=sys.stderr, flush=True)

    client.on_connect = on_connect
    client.on_message = on_message
    signal.signal(signal.SIGTERM, lambda *a: sys.exit(0))
    client.connect_async(args.mqtt_host, args.mqtt_port, 60)
    try:
        client.loop_forever(retry_first_connection=True)
    except KeyboardInterrupt:
        pass
    finally:
        logger.out.close()


if __name__ == "__main__":
    main()
