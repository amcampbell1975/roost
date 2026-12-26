# Anker scripts

Python tools that read Anker SOLIX devices over local Modbus TCP (no cloud) and publish the values to MQTT.
Enable **Modbus TCP** (Third-Party Control Settings) for each device in the Anker app first, and note its IP address.

| Script | Device | Topics |
| --- | --- | --- |
| `anker-mqtt-gateway/` (submodule) | Solarbank 4 E5000 Pro | `anker/...` (battery SOC, power, ...) |
| `smartmeter_mqtt.py` | Smart Meter Gen 2 (single phase) | `ankermeter/...` |
| `solarbank4_mqtt.py` | Solarbank 4 E5000 Pro (older standalone script) | `solarbank4/...` |

Run one reader per device at a time. A device may refuse connections while another client is reading it.

## Python virtual environment

Run these from the `anker/` folder of the repository. The packages are pinned to the versions `anker-mqtt-gateway` uses.

```bash
cd ~/roost/anker                      # adjust to where the repository is cloned
sudo apt install python3-venv         # Raspberry Pi OS / Debian, once
python3 -m venv .venv                 # create the environment in anker/.venv
source .venv/bin/activate             # the prompt now starts with (.venv)
pip install --upgrade pip
pip install pymodbus==3.14.0 paho-mqtt==2.1.0
```

Leave the environment with `deactivate`. Next time, only `source .venv/bin/activate` is needed.
`.venv/` must not be committed: if `git status` lists it, add `anker/.venv/` to `.gitignore`.

## Smart Meter Gen 2 (`smartmeter_mqtt.py`)

Check the register addresses and scaling against the Anker app first (the addresses are not yet confirmed on this meter):

```bash
source .venv/bin/activate
python smartmeter_mqtt.py --meter-ip 192.168.1.132 --scan
```

Then run the bridge:

```bash
python smartmeter_mqtt.py --meter-ip 192.168.1.132 --mqtt-host 192.168.1.250
```

Useful options: `--interval 10` (seconds), `--invert` (flip the power sign if the clamp is fitted backwards),
`--prefix ankermeter`, `--mqtt-user` / `--mqtt-pass`, `-v` (debug output). `--help` lists everything.
Check the readings with `mosquitto_sub -h 192.168.1.250 -t 'ankermeter/#' -v`.

## Solarbank gateway (`anker-mqtt-gateway/`)

The gateway is a git submodule of its own project. Fetch it once after cloning, then give it its own environment:

```bash
cd ~/roost
git submodule update --init anker-mqtt-gateway
cd anker-mqtt-gateway
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
cp .env.sample .env                   # set MODBUS_HOST (the Solarbank IP) and MQTT_HOST, optionally METER_HOST
python app.py
```

## Running as a service

Use the Python inside the virtual environment, so systemd does not need to activate it. Example `ExecStart` lines
(adjust the paths and user to your setup):

```ini
# smartmeter_mqtt.py
WorkingDirectory=/home/campbell/roost/anker
ExecStart=/home/campbell/roost/anker/.venv/bin/python -u smartmeter_mqtt.py --meter-ip 192.168.1.132

# anker-mqtt-gateway
WorkingDirectory=/home/campbell/roost/anker-mqtt-gateway
ExecStart=/home/campbell/roost/anker-mqtt-gateway/.venv/bin/python -u app.py
```

Then `sudo systemctl daemon-reload`, `sudo systemctl enable --now <service name>` and `sudo journalctl -u <service name> -f`.
The gateway reads its settings from the `.env` file in its `WorkingDirectory`.

## Updating the packages

```bash
source .venv/bin/activate
pip install --upgrade pymodbus paho-mqtt
```

If a script stops working after an upgrade, go back to the pinned versions shown above.
