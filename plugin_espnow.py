from ESPythoNOW import *
import struct
import asyncio
import time
from plugin_base import PluginBase
import json
import requests, urllib3
import f3k_cl_competition

# ESPythoNOW adds 15 bytes of framing overhead to every message.
# ESP-NOW spec limit is 250 bytes payload -> 235 bytes for our JSON.
_ESPNOW_MAX_JSON = 235
# Conservative limit used when batching messages, leaving headroom.
_ESPNOW_JSON_LIMIT = 220

class ESPNow(PluginBase):
    def __init__(self, events, config):
        super().__init__(events, config)
        self.device = self.config.get('device', 'wlan0') # Default device
        self.broadcast = self.config.get('broadcast', True) # Default to broadcast
        self.format = self.config.get('format', 'json') # Default format json|struct
        self.port = None
        self.rate_limit = 1 / 3 # 3 updates per second in addition to the onSecond updates
        self._pause_task = None
        self.init_port()
    
    def write(self, s):
        if not self.broadcast:
            self.logger.warning("broadcast is off but not implemented")

        if len(s) > _ESPNOW_MAX_JSON:
            self.logger.error(f"Data too large for ESPNow packet: {len(s)} > {_ESPNOW_MAX_JSON}, dropping <{s}>")
            return
        
        #self.port.send("94:B9:7E:AD:0D:A0", s) ## m5stick 1
        if self.port:
             self.port.send("FF:FF:FF:FF:FF:FF", s)
        

    def write_message(self, msg_type='time', data={}):
        # time - time state
        # p_defs - batched pilot definitions
        # p_list - pilot ids in the current group
        message = json.dumps({'t': msg_type, 'd': data}, separators=(',', ':')).encode('ascii')
        self.logger.debug(f"Sending message: {message}, length: {len(message)}")
        self.write(message)

    @staticmethod
    def _section_code(section):
        """Section code for ESPNow. Gap and Announce sections both return 'ST'
        from get_serial_code(), so give them distinct codes here."""
        if section is None:
            return 'ST'
        if isinstance(section, f3k_cl_competition.AnnounceSection):
            return 'AN'
        if isinstance(section, f3k_cl_competition.ShowTimeSection):
            return 'TD'
        if isinstance(section, f3k_cl_competition.GapSection):
            return 'WA'
        return section.get_serial_code()

    def _build_time_payload(self, state, running=None):
        """Compact v2 'time' payload.

        st  raw slot_time (seconds remaining, ceil)
        rm  remaining ms at build time
        run False when paused
        of  countdown offset added to st for display
        nf  no-fly
        sc  section serial code
        sl  section length (s)
        r/g/f  round number / group letter / flight number
        tn  task name without prefix

        Time-of-day mode (event not running; sc == 'TD') is not a countdown:
        it sends only sc and hm (current local time as "HH:MM"), and
        receivers should display hm directly.
        """
        if isinstance(state.section, f3k_cl_competition.ShowTimeSection):
            return {'sc': 'TD', 'hm': time.strftime('%H:%M', time.localtime())}

        if running is None:
            running = bool(state.player.started)
        section = state.section
        if running and state.end_time:
            rm = max(0, round((state.end_time - time.time()) * 1000))
        else:
            rm = int(state.slot_time) * 1000

        raw_task = state.round.task_name if state.round else '--------'
        task_name = raw_task.split('- ', 1)[1] if '- ' in raw_task else raw_task

        return {
            'st': int(state.slot_time),
            'rm': rm,
            'run': running,
            'of': getattr(section, 'countdown_offset', 0) if section else 0,
            'nf': state.is_no_fly(),
            'sc': self._section_code(section),
            'sl': section.sectionTime if section else 0,
            'r': state.round.round_number if state.round else '-',
            'g': state.group.group_letter if state.group else '-',
            'f': section.get_flight_number() if section else '-',
            'tn': task_name,
        }

    def _send_pilot_defs(self, state):
        """Send pilot definitions as one or more size-safe 'p_defs' packets."""
        pilots = [
            state.player.pilots[pid].get_dict()
            for pid in state.group.pilots
            if pid in state.player.pilots
        ]
        batch = []
        for pilot in pilots:
            batch.append(pilot)
            probe = json.dumps({'t': 'p_defs', 'd': batch}, separators=(',', ':')).encode('ascii')
            if len(probe) >= _ESPNOW_JSON_LIMIT and len(batch) > 1:
                batch.pop()
                self.write_message('p_defs', batch)
                batch = [pilot]
        if batch:
            self.write_message('p_defs', batch)


    def callback(self, from_mac, to_mac, msg):
        ## We're not listening for anything here.
        self.logger.info(f"Received: {from_mac}, {msg}")
        try:
            msg_dict = json.loads(msg)
        except:
            self.logger.error("Failed to decode json.")
        try:
            command = msg_dict['command'].strip()
        except KeyError:
            return
        c = {'<SKIP': 'skip_previous','SKIP>':'skip_next','UN/PAUSE':'pause','REW':'skip_back','FWD':'skip_fwd'}.get(command, 'pause')
        try: 
            response = requests.post(f'http://localhost/control/{c}', json = msg_dict)
        except requests.RequestException as e:
                          self.logger.error(f"Error sending state to {self.url}: {e}")
                          self.failure_count += 1
                          return
        except urllib3.exceptions.MaxRetryError as e:
                          self.logger.error(f"Max retries exceeded while sending state to {self.url}: {e}")
                          self.logger.error(f"Disabling plugin to prevent further errors.")
                          self.url = None
                          return
        #for item in msg_dict:
            #self.events.trigger("player.pause")
    
    def init_port(self):
        try:
            self.port = ESPythoNow(interface=self.device, accept_all=True, callback=self.callback)
            self.port.start()
            self.logger.debug(f"ESPNow connection opened {self.port}")
        except:
            self.logger.error(f"Couldn't start ESPNow {self.device}")

    async def onTick(self, state, ignore_rate_limit=False):
        if ignore_rate_limit or not self.limit_rate():
            self.write_message('time', self._build_time_payload(state))

    async def onSecond(self, state):
        ## Guaranteed packet at every second boundary (aligns with audio callouts)
        self.write_message('time', self._build_time_payload(state))

        ## Decide if we want to send group/pilot info (doing it less frequently)
        ## In prep section - send pilot defs every minute and at start of section
        if isinstance(state.section, f3k_cl_competition.PrepSection):
            if (state.slot_time % 60 == 55) or (state.slot_time == state.section.sectionTime):
                self._send_pilot_defs(state)
                self.write_message('p_list', state.group.pilots)

    async def onPause(self, state):
        ## Tell receivers we are paused, then keep a 1 Hz run:false heartbeat
        ## going (tick/second events do not fire while paused).
        self.write_message('time', self._build_time_payload(state, running=False))
        if self._pause_task and not self._pause_task.done():
            self._pause_task.cancel()
        self._pause_task = asyncio.create_task(self._pause_heartbeat(state))

    async def _pause_heartbeat(self, state):
        player = state.player
        try:
            while not player.started and player.state is state:
                await asyncio.sleep(1)
                if player.started or player.state is not state:
                    break
                self.write_message('time', self._build_time_payload(state, running=False))
        except asyncio.CancelledError:
            raise
        except Exception as e:
            self.logger.error(f"Pause heartbeat failed: {e}")


