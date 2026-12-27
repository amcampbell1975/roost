# https://community.home-assistant.io/t/midea-branded-ac-s-with-esphome-no-cloud/265236/703?page=36

import minimalmodbus
import serial
import time
import paho.mqtt.client as mqtt #sudo apt install python3-paho-mqtt
import os
import sys
import logging
import json
import threading
from logging.handlers import RotatingFileHandler

instrument = minimalmodbus.Instrument('/dev/ttyUSB0', 1)  # port name, slave address (in decimal)
instrument.serial.baudrate = 9600
instrument.serial.bytesize = 8
instrument.serial.parity   = serial.PARITY_NONE
instrument.serial.stopbits = 1
instrument.serial.timeout  = 1.00          # seconds

instrument.mode = minimalmodbus.MODE_RTU  
instrument.clear_buffers_before_each_transaction = True
instrument.debug=False


logger = logging.getLogger('mylogger')
logging.basicConfig(level=logging.INFO)
handler = RotatingFileHandler('/tmp/midea_mqtt_control.log.txt', maxBytes=100000, backupCount=3) 
formatter = logging.Formatter('%(asctime)s - %(levelname)s - %(message)s')
handler.setFormatter(formatter)
logger.addHandler(handler)
logger.setLevel(logging.DEBUG)
logger.setLevel(1)


# Hot water schedule (local time of this computer). In TIMER mode the hot water target follows
# HW_SCHEDULE: each entry is (hour, minute, temperature) and applies from that time until the next
# entry (the last entry runs on past midnight to the first). A temperature of 20 means hot water off.
# It is applied when the wanted temperature changes, so a manual change from the heat pump's panel
# lasts until the next entry.
#
# Mode, set through the retained MQTT topic midea/mode:
#   "timer"  - follow the schedule. Selecting it applies the schedule straight away (outside the
#              ON-OFF times that means hot water off).
#   "manual" - never touch the heat pump on a schedule. Any midea/set_temperature message (the buttons
#              on the CYD) switches to manual and sets that temperature; the script publishes
#              "manual" to midea/mode so displays can follow.
# After a restart the script resumes the mode held in the retained message, or TIMER if there is none.
HW_SCHEDULE = [               # (hour, minute, degrees C 20..60; 20 = off), in any order
#   (H ,  M,  T)
    ( 2, 30, 60),             # cheap-rate electricity: heat to 60 C
    ( 5,  0, 20),             # off
    (16,  0, 45),             # evening: keep the top of the tank at 45 C for showers
    (20, 00, 20),             # off until 02:30
]
HW_OFF_TEMP = 20

# State kept over a restart or power cycle, in a small JSON file next to this script:
#   {"mode": "timer" or "manual", "manual_temperature": 20..60 (20 = off)}
# It is written whenever the mode changes or a temperature / off button is used. At start-up the file wins over the
# retained midea/mode message (which is then re-published to match, so displays follow). If there is no file yet,
# the retained message is used as before, or TIMER if there is none.
# In manual mode the saved temperature is written to the heat pump again at start-up when RESTORE_MANUAL_ON_START
# is True; set it to False to leave the heat pump as it is.
STATE_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "midea_state.json")
RESTORE_MANUAL_ON_START = True

# The MQTT callback runs in another thread; only one thread may use the modbus port at a time.
modbus_lock = threading.Lock()

timer_lock         = threading.Lock()   # protects timer_mode and hw_scheduled_state
timer_mode         = None               # None until known, then True (timer) or False (manual)
hw_scheduled_state = None               # temperature last applied by the schedule; None until applied once
mode_received      = threading.Event()  # set when midea/mode has been received (retained message)
state_lock         = threading.Lock()   # protects STATE_FILE writes and saved_manual_temperature
saved_manual_temperature = None         # last manual setting: 20..60, or 0 = off, None until one is used
state_from_file    = False              # True when the mode came from STATE_FILE
startup_done       = False              # False until start-up has finished; the retained mode is ignored before then if the file was read


def save_state():
    """Write the mode and the last manual temperature to STATE_FILE (atomically, so a power cut cannot corrupt it)."""
    with state_lock:
        state = {"mode": "timer" if timer_mode else "manual", "manual_temperature": saved_manual_temperature}
        try:
            tmp = STATE_FILE + ".tmp"
            with open(tmp, "w") as f:
                json.dump(state, f)
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp, STATE_FILE)
        except OSError as e:
            logger.error("Could not save %s: %s" %(STATE_FILE, e))


def load_state():
    """Read STATE_FILE. Sets timer_mode and saved_manual_temperature, and returns True if a valid file was read."""
    global timer_mode, saved_manual_temperature
    try:
        with open(STATE_FILE) as f:
            state = json.load(f)
        mode = state["mode"]
        if mode not in ("timer", "manual"):
            raise ValueError("bad mode %r" %(mode,))
        temp = state.get("manual_temperature")
        if temp is not None:
            temp = int(temp)
            temp = 0 if temp < 20 else min(60, temp)
    except FileNotFoundError:
        logger.info("No saved state (%s)" %(STATE_FILE,))
        return False
    except (OSError, ValueError, KeyError, TypeError) as e:
        logger.error("Ignoring unreadable %s: %s" %(STATE_FILE, e))
        return False
    timer_mode = (mode == "timer")
    saved_manual_temperature = temp
    logger.info("Restored state: mode %s, manual temperature %s" %(mode, temp))
    return True

def hw_schedule_wanted(t):
    """Scheduled temperature (20 = off) at time t (a time.struct_time)."""
    minutes = t.tm_hour * 60 + t.tm_min
    entries = sorted((h * 60 + m, temp) for h, m, temp in HW_SCHEDULE)
    wanted = entries[-1][1]                     # before the first entry: the last one carries over midnight
    for start, temp in entries:
        if start <= minutes:
            wanted = temp
    return max(HW_OFF_TEMP, min(60, wanted))


def apply_timer_schedule(force=False):
    """In timer mode, write the scheduled temperature when it has changed (or when force is set)."""
    global hw_scheduled_state
    with timer_lock:
        if not timer_mode:
            return
        wanted = hw_schedule_wanted(time.localtime())
        if force or wanted != hw_scheduled_state:   # also true on the first pass after start-up
            if wanted > HW_OFF_TEMP:
                Modbus_HW(enable=True, temperature=wanted)
                logger.info("Schedule: enable HW at %d C" %wanted)
            else:
                Modbus_HW(enable=False, temperature=HW_OFF_TEMP)
                logger.info("Schedule: disable HW")
            hw_scheduled_state = wanted


def set_timer_mode(enabled):
    """Change mode. Returns True if it changed. Does not touch the heat pump or publish."""
    global timer_mode
    with timer_lock:
        changed = (timer_mode != enabled)
        timer_mode = enabled
    if changed:
        logger.info("Mode: %s" %("timer" if enabled else "manual"))
        save_state()
    return changed


# The callback for when the client receives a CONNACK response from the server.
def on_connect(client, userdata, flags, rc):
    logger.info("Connected with result code "+str(rc))
    client.subscribe("midea/set_temperature")
    client.subscribe("midea/set_power")
    client.subscribe("midea/mode")

    # Subscribing in on_connect() means that if we lose the connection and
    # reconnect then subscriptions will be renewed.


def on_message(client, obj, msg):
    logger.info("on_message() " +  msg.topic + " " + str(msg.qos) + " " + str(msg.payload))

# The callback for when a PUBLISH message is received from the server.
def on_message(client, userdata, msg):
    logger.info(msg.topic+" "+str(msg.payload))
    if msg.topic=="midea/mode":
       if state_from_file and not startup_done:        # the saved state wins at start-up; it is re-published afterwards
           mode_received.set()
           return
       wanted_timer = msg.payload.decode(errors="ignore").strip().lower() == "timer"
       was_timer = timer_mode
       set_timer_mode(wanted_timer)
       mode_received.set()
       if wanted_timer and not was_timer:
           apply_timer_schedule(force=True)            # switching to timer applies the schedule at once
    elif msg.topic=="midea/set_temperature":
       if set_timer_mode(False):                       # a temperature button means manual mode
           client.publish("midea/mode", "manual", retain=True)
       p=str(msg.payload)
       p=p[2:-1] # skip the first 2 and last chars b'1.234'
       temperature=float(p)
       temperature=int(temperature)
       set_manual_temperature(temperature)


def Modbus_HW(enable=True, temperature=45):# min=20 Max=60
    fp= open("hotwater_log.txt", "a")
    fp.write("Modbus_HW(%d,%d) %s\n" %(enable,temperature,time.asctime()))
    fp.close()

    logger.info("Modbus_HW(%d,%d)" %(enable,temperature))
    if enable:
         POWER = 0x4
    else:
         POWER = 0x0
    with modbus_lock:
        instrument.write_register(0, POWER, 0)  # Registernumber, number of decimals
        instrument.write_register(4, temperature, 0)  # Registernumber, number of decimals


def set_manual_temperature(temperature):
    """Write a manual hot water setting to the heat pump (below 20 = off) and remember it over a restart."""
    global saved_manual_temperature
    if temperature<20 :
        temperature=0                      # 0 = off (remembered as 0 so a restart switches it off again)
        Modbus_HW(enable=False, temperature=HW_OFF_TEMP)
    else:
        if temperature>60:
            temperature=60
        Modbus_HW(enable=True, temperature=temperature)
    logger.info("Setting temperature     = %d" %(temperature))
    saved_manual_temperature = temperature
    save_state()


# Extra live power/COP registers (value = register / 100). Not every unit implements all of them, so each is read
# on its own: a register the heat pump rejects is skipped (and logged once) without affecting the readings above.
# (register, MQTT topic, unit). Register meanings come from forum/GitHub register lists and are NOT confirmed for this
# unit: check the values against the unit's display/known power before relying on them.
EXTRA_REGISTERS = [
    (138, "midea/water_flow_m3h",       "m3/h"),   # water flow rate (two independent register lists)
    (139, "midea/reg139",               ""),       # unknown (probably real-time heating figure), /100. Watch it
    (140, "midea/heating_capacity_kw",  "kW"),     # live thermal output (one list names it Heat_Pump_Capacity)
    (141, "midea/power_input_kw",       "kW"),     # live electrical input
    (142, "midea/cop",                  ""),       # live COP
    (178, "midea/cooling_capacity_kw",  "kW"),
    (179, "midea/cooling_renewable_kw", "kW"),
    (180, "midea/cooling_power_kw",     "kW"),
    (181, "midea/eer",                  ""),
    (182, "midea/dhw_capacity_kw",      "kW"),     # live hot water thermal output
    (183, "midea/dhw_renewable_kw",     "kW"),
    (184, "midea/dhw_power_kw",         "kW"),     # live hot water electrical input
    (185, "midea/dhw_cop",              ""),
    (186, "midea/modbus_version",       ""),
]
extra_register_failed = set()

# Whole-number status registers (published as the raw integer, not divided by 100). Each is read on its own, so a
# register the heat pump rejects is skipped without affecting the others. Meanings are from published register lists
# and are NOT confirmed for this unit; watch midea/actual_mode while the heat pump heats the tank and then the house
# to find out which value means hot water.
STATUS_REGISTERS = [
    (100, "midea/compressor_frequency_hz"),  # compressor frequency, Hz (0 = compressor stopped)
    (101, "midea/actual_mode"),              # actual operating mode: 0 off, 2 cooling, 3 heating, DHW value unknown
    (124, "midea/fault_code"),               # fault / protection code (0 = none)
    (128, "midea/status_bits"),              # status bit field (compressor, pump, defrost etc, unconfirmed)
]

# Cumulative energy counters, registers 143-177. Energies are 32 bit values stored as two 16 bit registers (first
# register = high word, second = low word). Units: kWh x1 on R32 units, kWh x100 on R290 units, so set ENERGY_SCALE
# to 1.0 (R32) or 0.01 (R290). Efficiency values are x100. As with the registers above, the layout is taken from
# published register lists and is NOT confirmed for this unit; the raw words are also published as midea/raw/<n> so
# the decoding can be checked (and corrected) against real data.
ENERGY_SCALE        = 1.0
ENERGY_BLOCK        = (143, 35)         # first register, count: 143..177
PUBLISH_RAW_ENERGY  = True
ENERGY_PAIRS = [   # (first register, topic)
    (143, "midea/total_electric_energy_kwh"),       # total electricity consumed
    (145, "midea/total_heat_energy_kwh"),           # total heat produced
    (154, "midea/heating_energy_kwh"),              # space heating: heat produced
    (156, "midea/heating_renewable_energy_kwh"),
    (158, "midea/heating_electric_energy_kwh"),     #                electricity consumed
    (161, "midea/cooling_energy_kwh"),
    (163, "midea/cooling_renewable_energy_kwh"),
    (165, "midea/cooling_electric_energy_kwh"),
    (168, "midea/dhw_energy_kwh"),                  # hot water: heat produced
    (170, "midea/dhw_renewable_energy_kwh"),
    (172, "midea/dhw_electric_energy_kwh"),         #            electricity consumed
]
ENERGY_RATIOS = [  # (register, topic), value = register / 100
    (160, "midea/heating_cumulative_cop"),
    (167, "midea/cooling_cumulative_eer"),
    (174, "midea/dhw_cumulative_cop"),
]
energy_block_failed = False

def read_energy_block():
    """Return {register: raw word} for ENERGY_BLOCK, or {} if the heat pump rejects it. Caller holds modbus_lock."""
    global energy_block_failed
    first, count = ENERGY_BLOCK
    try:
        words = instrument.read_registers(first, count)
    except Exception as e:
        if not energy_block_failed:
            energy_block_failed = True
            logger.info("energy registers %d..%d not read: %s" %(first, first+count-1, e))
        return {}
    return dict((first+i, w) for i, w in enumerate(words))

def energy_messages(words):
    """Turn the raw words into a list of (topic, text) MQTT messages."""
    messages = []
    for register, topic in ENERGY_PAIRS:
        if register in words and register+1 in words:
            value = ((words[register] << 16) | words[register+1]) * ENERGY_SCALE
            messages.append((topic, "%.2f" %value))
    for register, topic in ENERGY_RATIOS:
        if register in words:
            messages.append((topic, "%.2f" %(words[register] / 100.0)))
    if PUBLISH_RAW_ENERGY:
        for register in sorted(words):
            messages.append(("midea/raw/%d" %register, str(words[register])))
    return messages


def read_extra_registers():
    """Return {topic: value} for the EXTRA_REGISTERS that could be read. Caller holds modbus_lock."""
    result = {}
    for register, topic, unit in EXTRA_REGISTERS:
        try:
            result[topic] = instrument.read_register(register, 0) / 100.0
        except Exception as e:
            if register not in extra_register_failed:
                extra_register_failed.add(register)
                logger.info("register %d (%s) not read: %s" %(register, topic, e))
    return result


def read_status_registers():
    """Return {topic: integer} for the STATUS_REGISTERS that could be read. Caller holds modbus_lock."""
    result = {}
    for register, topic in STATUS_REGISTERS:
        try:
            result[topic] = instrument.read_register(register, 0)
        except Exception as e:
            if register not in extra_register_failed:
                extra_register_failed.add(register)
                logger.info("register %d (%s) not read: %s" %(register, topic, e))
    return result


import time
logger.info("Waiting 30 seconds before starting")

time.sleep(30)


state_from_file = load_state()      # the saved mode and manual temperature, if there is a state file

client = mqtt.Client()
client.on_connect = on_connect
client.on_message = on_message

logger.info("Attempting to connect")
client.connect("192.168.1.250", 1883, 60)
logger.info("Connected")

client.loop_start()

if state_from_file:
    # The saved state wins. Let the retained midea/mode message pass (it is ignored), then re-publish the saved mode
    # so displays follow, and in manual mode put the saved setting back on the heat pump. In timer mode the main
    # loop applies the schedule at once.
    mode_received.wait(5)
    startup_done = True
    client.publish("midea/mode", "timer" if timer_mode else "manual", retain=True)
    if not timer_mode and RESTORE_MANUAL_ON_START and saved_manual_temperature is not None:
        set_manual_temperature(saved_manual_temperature)
else:
    # No state file: the retained midea/mode message arrives straight after subscribing; with none, start in timer mode.
    if not mode_received.wait(5):
        if set_timer_mode(True):
            client.publish("midea/mode", "timer", retain=True)
    startup_done = True
    save_state()

while True:
   t= time.localtime()
   #print("now=" , t.tm_hour, t.tm_min ,t.tm_sec, " " , time.asctime())

   apply_timer_schedule()                     # does nothing in manual mode

   with modbus_lock:
      read_current                              = instrument.read_register(118, 0)  
      read_voltage                              = instrument.read_register(119, 0)  
      read_power_mode                           = instrument.read_register(0, 0)    
      read_fan_speed                            = instrument.read_register(102, 0)  
      read_target_temperature                   = instrument.read_register(4, 0)    
      read_water_in                             = instrument.read_register(104, 0)  
      read_water_out                            = instrument.read_register(105, 0)  
      read_condenser_temp_t3                    = instrument.read_register(106, 0)  
      read_outdoor_temp_t4                      = instrument.read_register(107, 0)  
      read_discharge_temp                       = instrument.read_register(108, 0)  
      read_suction_temp                         = instrument.read_register(109, 0)  
      read_total_water_outlet_temp_t1           = instrument.read_register(110, 0)  
      read_water_outlet_after_backup_heater_t1b = instrument.read_register(111, 0)  
      read_refrigerant_liquid_temp_t2           = instrument.read_register(112, 0)  
      read_refrigerant_gas_temp_t2              = instrument.read_register(113, 0)  
      read_room_temperature_ta                  = instrument.read_register(114, 0)  
      read_DHW_tank_temp_t5                     = instrument.read_register(115, 0)  
      read_high_pressure                        = instrument.read_register(116, 0)  
      read_low_pressure                         = instrument.read_register(117, 0)  
      read_function_setting                     = instrument.read_register(5, 0)    # bit 6 Silent mode (0=Normal, 1=silent) Bit 7 (0=level1 silent, 1=level2 silent) 


   with modbus_lock:
      extra_values = read_extra_registers()
      status_values = read_status_registers()
      energy_words = read_energy_block()

   logger.info("midea/current %d"                           %read_current)
   logger.info("midea/voltage %d"                           %read_voltage)
   logger.info("midea/power_mode %d"                        %read_power_mode) #(HW=bit2 CH=bit1)
   logger.info("midea/fan_speed %d"                         %read_fan_speed)
   logger.info("midea/target_temperature %d"                %read_target_temperature)
   logger.info("midea/water_in %d"                          %read_water_in)
   logger.info("midea/water_out %d"                         %read_water_out)
   logger.info("midea/t3 %d"                                %read_condenser_temp_t3)
   logger.info("midea/t4 %d"                                %read_outdoor_temp_t4)
   logger.info("midea/DHW_tank_temperature %d"              %read_DHW_tank_temp_t5)
   logger.info("midea/total_water_outlet_temperature %d"    %read_total_water_outlet_temp_t1)
   logger.info("midea/water_outlet_after_backup_heater %d"  %read_water_outlet_after_backup_heater_t1b)
   logger.info("midea/refrigerant_liquid_temperature %d"    %read_refrigerant_liquid_temp_t2)
   logger.info("midea/refrigerant_gas_temperature %d"       %read_refrigerant_gas_temp_t2)
   logger.info("midea/room_temperature %d"                  %read_room_temperature_ta)
   logger.info("midea/high_pressure %d"                     %read_high_pressure)
   logger.info("midea/low_pressure %d"                      %read_low_pressure)
   logger.info("midea/outside_temperature %d"               %read_outdoor_temp_t4)
   logger.info("midea/condenser_temperature %d"             %read_condenser_temp_t3)
   logger.info("midea/function_setting %d"                  %read_function_setting)

   client.publish("midea/current"                         , str(read_current))
   client.publish("midea/voltage"                         , str(read_voltage))
   client.publish("midea/power_mode"                      , str(read_power_mode))
   client.publish("midea/fan_speed"                       , str(read_fan_speed))
   client.publish("midea/target_temperature"              , str(read_target_temperature))
   client.publish("midea/water_in"                        , str(read_water_in))
   client.publish("midea/water_out"                       , str(read_water_out))
   client.publish("midea/t3"                              , str(read_condenser_temp_t3))
   client.publish("midea/t4"                              , str(read_outdoor_temp_t4))
   client.publish("midea/DHW_tank_temperature"            , str(read_DHW_tank_temp_t5))
   client.publish("midea/total_water_outlet_temperature"  , str(read_total_water_outlet_temp_t1))
   client.publish("midea/water_outlet_after_backup_heater", str(read_water_outlet_after_backup_heater_t1b))
   client.publish("midea/refrigerant_liquid_temperature"  , str(read_refrigerant_liquid_temp_t2))
   client.publish("midea/refrigerant_gas_temperature"     , str(read_refrigerant_gas_temp_t2))
   client.publish("midea/room_temperature"                , str(read_room_temperature_ta))
   client.publish("midea/high_pressure"                   , str(read_high_pressure))
   client.publish("midea/low_pressure"                    , str(read_low_pressure))
   client.publish("midea/outside_temperature"             , str(read_outdoor_temp_t4))
   client.publish("midea/condenser_temperature"           , str(read_condenser_temp_t3))
   client.publish("midea/function_setting"                , str(read_function_setting))

   for register, topic, unit in EXTRA_REGISTERS:
      if topic in extra_values:
         logger.info("%s %.2f %s (register %d)" %(topic, extra_values[topic], unit, register))
         client.publish(topic, "%.2f" %extra_values[topic])

   for register, topic in STATUS_REGISTERS:
      if topic in status_values:
         logger.info("%s %d (register %d)" %(topic, status_values[topic], register))
         client.publish(topic, str(status_values[topic]))

   for topic, text in energy_messages(energy_words):
      if not topic.startswith("midea/raw/"):      # keep the raw words out of the (small, rotating) log file
         logger.info("%s %s" %(topic, text))
      client.publish(topic, text)

   time.sleep(30)

instrument.serial.close()


"""

##############################################################


for i in range(0,14):
#for i in range(100,187):
#for i in range(200,236):
#for i in range(300,500):
   value = instrument.read_register(i, 0)  # Registernumber, number of decimals
   print(i ,value)


#value = instrument.read_register(115, 0)  # Registernumber, number of decimals
#print("115 Sensor Tank Temperature   =  " ,value)

value = instrument.read_register(4, 0)  # Registernumber, number of decimals
print("4   Tank Target Temperature   =  " ,value)

value = 40    # min=20 Max=60
instrument.write_register(4, value, 0)  # Registernumber, number of decimals
print("4   Tank Target Temperature [Set] =>  " ,value)


value = instrument.read_register(4, 0)  # Registernumber, number of decimals
print("4   Tank Target Temperature   =  " ,value)


#####################################
value = instrument.read_register(0, 0)  # Registernumber, number of decimals
print("0  Power On/Off (HW=bit2 CH=bit1)    =  " ,bin(value))

value = 0x4
instrument.write_register(0, value, 0)  # Registernumber, number of decimals
print("0  Power On/Off  [Set] =>  " , bin(value))

value = instrument.read_register(0, 0)  # Registernumber, number of decimals
print("0  Power On/Off (HW=bit2 CH=bit1)    =  " ,bin(value))
###################################





#value = instrument.read_register(5, 0)  # Registernumber, number of decimals
#print("5 Function (Silent bit6/7)    =  " ,bin(value))
"""



"""
value = instrument.read_register(100, 0)  # Registernumber, number of decimals
print("100 Freq        =  " ,value)
value = instrument.read_register(101, 0)  # Registernumber, number of decimals
print("101 Mode        =  " ,value)
value = instrument.read_register(102, 0)  # Registernumber, number of decimals
print("102 Fan Speed   =  " ,value)
value = instrument.read_register(103, 0)  # Registernumber, number of decimals
print("103 PVM         =  " ,value)
value = instrument.read_register(104, 0)  # Registernumber, number of decimals
print("104 Water in    =  " ,value)
value = instrument.read_register(105, 0)  # Registernumber, number of decimals
print("105 Water out   =  " ,value)
value = instrument.read_register(106, 0)  # Registernumber, number of decimals
print("106 T3   =  " ,value)
value = instrument.read_register(107, 0)  # Registernumber, number of decimals
print("107 T4   =  " ,value)

value = instrument.read_register(108, 0)  # Registernumber, number of decimals
print("108 XXXXX   =  " ,value)

"""
value = instrument.read_register(118, 0)  # Registernumber, number of decimals
print("118 Current   =  " ,value)
value = instrument.read_register(119, 0)  # Registernumber, number of decimals
print("119 Voltage   =  " ,value)


"""
value = instrument.read_register(128, 0)  # Registernumber, number of decimals
print("128 Status   =  " ,hex(value) )
value = instrument.read_register(129, 0)  # Registernumber, number of decimals
print("129 Load   =  " , hex(value))

value = instrument.read_register(139, 0)  # Registernumber, number of decimals
print("139 Water Flow  =  " , value)

print ("------------------")
value = instrument.read_register(1, 0)  # Registernumber, number of decimals
print("1 Power  =  " , hex(value))


value = instrument.read_register(134, 0)  # Registernumber, number of decimals
print("134 DC current  =  " , (value))

value = instrument.read_register(135, 0)  # Registernumber, number of decimals
print("135 DC voltage  =  " , (value))

value = instrument.read_register(136, 0)  # Registernumber, number of decimals
print("136 outdoor temp  =  " , (value))


value = instrument.read_register(208, 0)  # Registernumber, number of decimals
print("208 HW up lim  =  " , (value))
value = instrument.read_register(209, 0)  # Registernumber, number of decimals
print("209 HW lo lim  =  " , (value))


value = instrument.read_register(0, 0)  # Registernumber, number of decimals
print("0   =  " , (value))
value = instrument.read_register(1, 0)  # Registernumber, number of decimals
print("1  =  " , (value))
value = instrument.read_register(2, 0)  # Registernumber, number of decimals
print("2  =  " , (value))
value = instrument.read_register(3, 0)  # Registernumber, number of decimals
print("3  =  " , (value))
value = instrument.read_register(4, 0)  # Registernumber, number of decimals
print("4  =  " , (value))

"""