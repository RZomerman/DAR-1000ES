import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class ControllerCheckTests(unittest.TestCase):
    def test_check_messages_and_unavailable_data(self):
        source = (ROOT / "main/sony_controller_check.c").read_text()
        formatter = source[source.index("static int64_t check_message("):
                           source.index("static void check_task(")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct {
  bool connected, wifi_connected, wifi_info_available, rssi_available;
  char ip[16], ssid[33];
  int rssi;
} sony_audio_network_t;
""" + formatter + r"""
int main(void) {
  char text[64];
  sony_audio_network_t a = {.connected=true, .wifi_connected=true,
      .wifi_info_available=true, .rssi_available=true, .rssi=-57,
      .ip="192.0.2.2", .ssid="A very long network name 1234567"};
  assert(check_message(0,&a,"192.0.2.1",text)==2500000 && !strcmp(text,"UART CONNECTED"));
  check_message(1,&a,"192.0.2.1",text); assert(!strcmp(text,"CTRL 192.0.2.1"));
  check_message(2,&a,"192.0.2.1",text); assert(!strcmp(text,"AUDIO 192.0.2.2"));
  assert(check_message(3,&a,"",text)==7000000 && !strcmp(text,"WIFI A very long network name 1234567"));
  check_message(4,&a,"",text); assert(!strcmp(text,"SIGNAL -57 dBm"));
  a.connected=false;
  check_message(0,&a,"",text); assert(!strcmp(text,"UART OFFLINE"));
  check_message(1,&a,"0.0.0.0",text); assert(!strcmp(text,"CTRL NO IP"));
  check_message(2,&a,"",text); assert(!strcmp(text,"AUDIO IP UNKNOWN"));
  check_message(3,&a,"",text); assert(!strcmp(text,"WIFI UNKNOWN"));
  check_message(4,&a,"",text); assert(!strcmp(text,"SIGNAL UNKNOWN"));
  a.connected=true; a.wifi_connected=false;
  check_message(3,&a,"",text); assert(!strcmp(text,"WIFI DISCONNECTED"));
  check_message(4,&a,"",text); assert(!strcmp(text,"SIGNAL UNKNOWN"));
  a.wifi_info_available=false;
  check_message(3,&a,"",text); assert(!strcmp(text,"WIFI UNKNOWN"));
  return 0;
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "check.c"
            path.write_text(harness)
            binary = Path(temp) / "check"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
