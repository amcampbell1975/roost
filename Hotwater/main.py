#!/usr/bin/python
# -*- coding:utf-8 -*-
import os
import sys
import logging
from logging.handlers import RotatingFileHandler
import time
import json
import SCR
import paho.mqtt.client as mqtt #sudo apt install python3-paho-mqtt

############################
TARGET=-50
LOAD=1100
Kp=0.5

# Only heat the tank with spare power while the Anker battery is full, so that battery energy is kept for the
# heat pump instead of being drained into the immersion heater. The state of charge (%) comes from the
# anker/battery/curr/battery_soc topic. The heater starts at BATTERY_FULL_PERCENT and stops again below
# BATTERY_STOP_PERCENT (a lower value stops it flip-flopping around the threshold; set both to 99 for no gap).
BATTERY_SOC_TOPIC    = "anker/battery/curr/battery_soc"

# Grid power has two sources, both in W with positive = import and negative = export (roost.py is no longer needed):
#  - METER_POWER_TOPIC: the Anker Smart Meter Gen 2 (anker/smartmeter_mqtt.py), the primary source because it
#    measures closer to reality. The payload is just the number.
#  - GRID_POWER_TOPIC: the Tasmota mains energy monitor, the backup. The payload is JSON such as
#    {"Time":"...","PowerMonitor": 2807.96, ...}.
# The backup is ignored while the meter has sent a reading within METER_TIMEOUT seconds, and the meter takes over
# again on its first good reading.
METER_POWER_TOPIC    = "ankermeter/total_power"
GRID_POWER_TOPIC     = "tele/tasmota_FE4918/SENSOR"
METER_TIMEOUT        = 120     # seconds without a meter reading before the Tasmota backup is used
# The controller gain Kp was tuned for one reading every 30 s (the Tasmota rate). The meter sends every 10 s, so the
# readings are averaged and the controller steps at most once per CONTROL_INTERVAL seconds with either source.
CONTROL_INTERVAL     = 30
CONTROL_JITTER       = 2       # a reading this many seconds early still counts, so a 30 s source is not skipped
BATTERY_FULL_PERCENT = 99
BATTERY_STOP_PERCENT = 97
BATTERY_SOC_MAX_AGE  = 600     # seconds. With no battery reading for this long the heater stays off.
############################


logger = logging.getLogger('mylogger')
logging.basicConfig(level=logging.INFO)
handler = RotatingFileHandler('/tmp/roost.log.txt', maxBytes=100000, backupCount=3) 
formatter = logging.Formatter('%(asctime)s - %(levelname)s - %(message)s')
handler.setFormatter(formatter)

logger.addHandler(handler)
logger.setLevel(logging.DEBUG)


import time
time.sleep(30)

battery_soc       = None    # last state of charge received (%), None until one arrives
battery_soc_time  = 0       # time.time() it arrived
battery_allows    = False   # True while the battery is full enough for the heater to run

grid_meter_last   = 0       # time.time() of the last Anker meter reading
grid_from_meter   = None    # which source the readings in grid_samples came from (None until the first)
grid_samples      = []      # readings (W) collected since the last controller step
last_step_time    = 0       # time.time() of the last controller step


def update_battery_allows():
    """Decide whether the heater may run: on at BATTERY_FULL_PERCENT, off below BATTERY_STOP_PERCENT, and off
    whenever the battery state of charge is unknown or out of date (safe default)."""
    global battery_allows
    if battery_soc is None or (time.time() - battery_soc_time) > BATTERY_SOC_MAX_AGE:
        allowed = False
    elif battery_soc >= BATTERY_FULL_PERCENT:
        allowed = True
    elif battery_soc < BATTERY_STOP_PERCENT:
        allowed = False
    else:
        allowed = battery_allows       # between the two limits: keep the current state
    if allowed != battery_allows:
        logger.info("Battery %s (soc=%s): heater %s" %("full enough" if allowed else "not full", battery_soc,
                                                      "allowed" if allowed else "blocked"))
    battery_allows = allowed


# The callback for when the client receives a CONNACK response from the server.
def on_connect(client, userdata, flags, rc):
    logger.info("Connected with result code "+str(rc))

    # Subscribing in on_connect() means that if we lose the connection and
    # reconnect then subscriptions will be renewed.
    client.subscribe(METER_POWER_TOPIC)
    client.subscribe(GRID_POWER_TOPIC)
    client.subscribe(BATTERY_SOC_TOPIC)
   


# The callback for when a PUBLISH message is received from the server.
def on_message(client, userdata, msg):
    global scr, battery_soc, battery_soc_time
    print(msg.topic+" "+str(msg.payload))

    if msg.topic == BATTERY_SOC_TOPIC:
        try:
            battery_soc      = float(msg.payload.decode("utf-8"))
            battery_soc_time = time.time()
        except ValueError:
            logger.info("Bad battery soc message: %s" %(msg.payload))
        update_battery_allows()
        return                       # the heater is adjusted when the next grid power message arrives

    if msg.topic == METER_POWER_TOPIC:
        try:
            power=float(msg.payload.decode("utf-8"))
        except ValueError:
            logger.info("Bad meter power message: %s" %(msg.payload))
            return                   # leave the heater as it is until a good reading arrives
        grid_reading(client, power, True)
    elif msg.topic == GRID_POWER_TOPIC:
        try:
            power=float(json.loads(msg.payload.decode("utf-8"))["PowerMonitor"])
        except (ValueError, KeyError, TypeError):
            logger.info("Bad grid power message: %s" %(msg.payload))
            return                   # leave the heater as it is until a good reading arrives
        grid_reading(client, power, False)


def grid_reading(client, power, from_meter):
    """One grid power reading from the Anker meter (primary) or the Tasmota monitor (backup). Readings are collected
    and the controller steps with their average, at most once per CONTROL_INTERVAL seconds."""
    global grid_meter_last, grid_from_meter, grid_samples, last_step_time
    now = time.time()
    if from_meter:
        grid_meter_last = now
    elif (now - grid_meter_last) < METER_TIMEOUT:
        return                       # the meter is available: the backup is not needed

    if from_meter != grid_from_meter:
        logger.info("Grid power source: %s" %("Anker meter" if from_meter else "Tasmota (backup)"))
        grid_from_meter = from_meter
        grid_samples = []            # never average readings from two different sensors

    grid_samples.append(power)
    if (now - last_step_time) < (CONTROL_INTERVAL - CONTROL_JITTER):
        return                       # not time for a controller step yet

    average = sum(grid_samples) / len(grid_samples)
    logger.info("Controller step: %d readings, average %.1f W" %(len(grid_samples), average))
    grid_samples = []
    last_step_time = now
    control_step(client, average)


def control_step(client, power):
    global scr
    delta_power= TARGET - power	# scr.load_power

    logger.info("The power            = %f" %(power))
    logger.info("The Target power     = %f" %(TARGET))
    logger.info("The scr.load_power   = %f" %(scr.load_power))
    logger.info("The delta_power      = %f" %(delta_power))
    logger.info("Battery soc          = %s  heater allowed = %s" %(battery_soc, battery_allows))

    update_battery_allows()
    if battery_allows:
        scr.load_power += delta_power*Kp
    else:
        scr.load_power = 0           # battery not full: heater off, and the controller does not wind up
    if scr.load_power<0 :
        scr.load_power=0
    if scr.load_power>LOAD :
        scr.load_power=LOAD
    new_angle=int( (scr.load_power/LOAD) * 180 ) 
    if new_angle==180:
         new_angle=179

    logger.info("New scr.load_power   = %f" %(scr.load_power))
    logger.info("New angle  =%f" %(new_angle) )

    scr.VoltageRegulation(2, new_angle ) #HW
    scr.VoltageRegulation(1, 180-new_angle ) #spare

    logger.info("Channel Enable")
    scr.ChannelEnable(2) # HW
    scr.ChannelEnable(1) # spare

    logger.info("Set Voltage Reg")

    client.publish("hotwater/power", str(scr.load_power))


client = mqtt.Client()
client.on_connect = on_connect
client.on_message = on_message


logger.info("Attempting to connect")
client.connect("192.168.1.250", 1883, 60)
logger.info("Connect")

scr = SCR.SCR(data_mode = 0)#0:I2C  1: UART
scr.load_power = 0
scr.test=90
try:
    scr.SetMode(1)
    scr.VoltageRegulation(1,0)
    scr.VoltageRegulation(2,0)
    scr.ChannelEnable(2)
    scr.ChannelEnable(1)
except:
    logger.info("Failure(A) exception...")
    scr.ChannelDisable(1)
    scr.ChannelDisable(2)
    scr.VoltageRegulation(1,0)
    scr.VoltageRegulation(2,0)
    exit()


client.loop_forever()

