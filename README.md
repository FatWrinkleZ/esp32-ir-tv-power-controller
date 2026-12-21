# SWTV: USB-serial IR power control for a Samsung TV

ESP-IDF (v5.x) firmware for an **ESP32-WROOM-32** dev board. It turns the board into an
infrared transmitter for a Samsung TV (tested target: **UN65MU6300**). A PC sends short text
commands over the board's USB serial port (the CP2102/CH340 bridge on UART0), and the
board sends the matching Samsung32 IR code.

Wi-Fi and Bluetooth are not used. The build includes only the `main` component and what it
depends on, so the radio stacks are not even linked.

```text
CMakeLists.txt         project file (COMPONENTS main -> no Wi-Fi/BT)
sdkconfig.defaults     log level WARN, console 115200, fast boot
main/
  Kconfig.projbuild    IR GPIO (default 4) and frames per command (default 3)
  ir_samsung.c/.h      RMT TX channel + Samsung32 encoder (38 kHz, 33% duty)
  main.c               code table + UART0 line protocol
```

## Hardware

The IR LED is a 940 nm LED driven by the RMT peripheral on **GPIO 4**. To use another pin,
change it in `idf.py menuconfig` → *SWTV IR transmitter* → *IR LED GPIO*
(`CONFIG_SWTV_IR_GPIO`).

### Option 1: direct drive (short range)

```text
GPIO4 ──[100 Ω]──►|── GND
                anode  cathode
```

A GPIO can only supply about 10–20 mA, so range is short. Tape the LED right next to the
TV's IR receiver window. This is the simplest setup that works reliably.

### Option 2: NPN transistor (longer range)

```text
            5V (VIN)
               │
             [33 Ω]
               │
              ─┴─  IR LED (anode on top)
              \ /
              ─┬─
               │ collector
GPIO4 ──[1 kΩ]──┤ base     2N2222 / S8050
               │ emitter
              GND
```

This drives about 100 mA of pulsed current from the 5 V USB rail (VIN), enough to reach
across a room. With a 33% carrier duty cycle and short bursts, a standard 5 mm IR LED
handles this. TO-92 pinouts vary by manufacturer, so check the E/B/C order in your
transistor's datasheet.

## IR protocol (Samsung32)

| Part   | Timing                                        |
|--------|-----------------------------------------------|
| Carrier| 38 kHz, 33% duty (RMT hardware carrier)       |
| Header | 4500 µs mark, 4500 µs space                   |
| Bit 0  | 560 µs mark, 560 µs space                     |
| Bit 1  | 560 µs mark, 1690 µs space                    |
| Data   | 32 bits, MSB first of the LIRC/IRremote value |
| Stop   | 560 µs mark                                   |
| Repeat | full frame ×3, 46 ms gap between frames       |

Codes are written the way LIRC/IRremote list them. Sending `0xE0E040BF` MSB first is the
same as address `0x07 0x07`, command `0x02`, `~0x02`, with each byte sent LSB first.

| Command  | Code         | Notes                          |
|----------|--------------|--------------------------------|
| `on`     | `0xE0E09966` | POWER_ON (discrete)            |
| `off`    | `0xE0E019E6` | POWER_OFF (discrete)           |
| `toggle` | `0xE0E040BF` | POWER (toggle)                 |
| `hdmi1`  | `0xE0E09768` | discrete input (commonly cited)|
| `hdmi2`  | `0xE0E07D82` |                                |
| `hdmi3`  | `0xE0E043BC` |                                |
| `hdmi4`  | `0xE0E0A35C` |                                |

The table is `k_commands[]` in [main/main.c](main/main.c). Use `raw XXXXXXXX` to try other
codes without reflashing.

## Serial protocol (version 1)

- UART0, **115200 8N1**, no flow control.
- One ASCII command per line, ending in `\n` (`\r\n` is accepted). Commands are
  case-insensitive, and leading, trailing and repeated whitespace is ignored. Lines over
  63 characters are rejected.
- Each reply is **one line ending in `\n`**, starting with `SWTV `. Ignore every other
  line, such as ROM boot text at reset.

| Send             | Reply                        | Action                    |
|------------------|------------------------------|---------------------------|
| *(boot)*         | `SWTV ready 1`               | printed once at startup   |
| `ping`           | `SWTV pong 1`                | –                         |
| `on`             | `SWTV ok on`                 | sends POWER_ON            |
| `off`            | `SWTV ok off`                | sends POWER_OFF           |
| `toggle`         | `SWTV ok toggle`             | sends POWER               |
| `hdmi1`…`hdmi4`  | `SWTV ok hdmi1`…`hdmi4`      | sends input code          |
| `raw E0E040BF`   | `SWTV ok raw`                | sends any 32-bit code (1–8 hex digits, optional `0x`) |
| anything else    | `SWTV error unknown command` | –                         |

`1` is the protocol version. A reply is sent after the IR frames have been transmitted,
which takes about 0.35 s. If the RMT driver fails, the reply is `SWTV error ir`, which you
should not see in practice.

ESP-IDF logging is set to WARN (bootloader and app), so in normal use the only output on
UART0 is the SWTV lines.

### Port open and reset

On most dev boards, DTR and RTS drive the EN and GPIO0 pins through the auto-reset
circuit. **The PC side should open the port with DTR and RTS both off.** If the board
resets anyway, it boots and prints `SWTV ready 1` in well under 1 s. A robust client
opens the port, waits for `SWTV ready` for up to ~1.5 s (or just sends `ping` until it
sees `SWTV pong 1`), and skips any line that does not start with `SWTV `.

## Build and flash

Run these from an ESP-IDF v5.x shell (*ESP-IDF PowerShell* / *ESP-IDF CMD* shortcut, or
after running `export.ps1`):

```powershell
idf.py set-target esp32        # first time only
idf.py build
idf.py -p COM5 flash monitor   # replace COM5; Ctrl+] exits the monitor
```

In the monitor, type `ping` and Enter. It should answer `SWTV pong 1`.

Optional settings are under `idf.py menuconfig` → **SWTV IR transmitter**: the IR GPIO and
the number of frames per command (1–5, default 3).

## Testing from Windows PowerShell

This needs no launcher or extra tools. Close `idf.py monitor` first, because only one
program can hold the COM port.

```powershell
$port = New-Object System.IO.Ports.SerialPort 'COM5', 115200, 'None', 8, 'One'
$port.DtrEnable   = $false     # don't reset the ESP32 through the auto-reset circuit
$port.RtsEnable   = $false
$port.NewLine     = "`n"
$port.ReadTimeout = 2000
$port.Open()

# Read until a line starting with "SWTV " (skips boot noise), or $null on timeout.
function Read-Swtv {
    try {
        while ($true) {
            $line = $port.ReadLine().Trim()
            if ($line.StartsWith('SWTV ')) { return $line }
        }
    } catch [System.TimeoutException] { return $null }
}

Start-Sleep -Milliseconds 1200   # in case the open reset the board anyway
$port.DiscardInBuffer()

$port.WriteLine('ping'); Read-Swtv   # -> SWTV pong 1
$port.WriteLine('on');   Read-Swtv   # -> SWTV ok on  (TV should power on)
$port.Close()
```

Replace `COM5` with your port. To find it, look in Device Manager → *Ports (COM & LPT)*,
or run `[System.IO.Ports.SerialPort]::GetPortNames()`.

## Troubleshooting

- **TV doesn't react.** A phone camera shows the IR LED flashing purple when you send
  `on`. Move the LED closer to the TV's receiver, or use the transistor circuit. Try
  `toggle`: if it works but `on`/`off` don't, your TV ignores the discrete codes. Test
  other codes with `raw`.
- **TV only reacts sometimes.** Raise *Frames sent per command* in menuconfig.
- **Board resets when the port opens.** The client is asserting DTR or RTS. Set both off,
  or wait for `SWTV ready 1` before sending.
