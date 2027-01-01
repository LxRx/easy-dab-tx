# Easy DAB+ Transmitter

A complete small DAB+ transmission chain built from cheap hardware:

- **ESP32-S3 boards** take an internet radio stream, encode it to DAB+ AAC-LC and send it through a WireGuard tunnel.
- **A Raspberry Pi 4** multiplexes the services into a DAB ensemble and generates the OFDM signal.
- **An ADALM-Pluto SDR** transmits it in VHF Band III.

An ordinary DAB+ radio receives the result: two services at 128 kbit/s on channel 11D (222.064 MHz).

> [!WARNING]
> **Use a cable and attenuators only.** The modulator service transmits whenever the Pi has power. Radiating a DAB signal
> needs a broadcast licence, a Band III band-pass filter and a measured output spectrum. This is a laboratory project.

## Contents

- [Status](#status)
- [Architecture](#architecture)
- [Hardware](#hardware)
- [Repository layout](#repository-layout)
- [Raspberry Pi setup from a clean image](#raspberry-pi-setup-from-a-clean-image)
- [ESP32-S3 encoders](#esp32-s3-encoders)
- [First transmission and automatic start](#first-transmission-and-automatic-start)
- [Operation](#operation)
- [Variants](#variants)
- [Technical details](#technical-details)
- [Test tools](#test-tools)
- [Troubleshooting](#troubleshooting)
- [Photos](#photos)
- [Roadmap](#roadmap)
- [Credits](#credits)
- [Licences](#licences)

## Status

| Part | State |
|---|---|
| Two ESP32-S3 encoders, 128 kbit/s AAC-LC, 48 kHz stereo | Working |
| EDI over TCP through WireGuard to the Pi | Working on a local network; **not yet tested over the real internet** |
| ODR-DabMux and ODR-DabMod on a Pi 4 (2 GB) | Working |
| ADALM-Pluto on 11D, by cable into a commercial radio | Working, clean audio |
| Start without help after a power cut | Working, on air about 21 s after the Pi starts |
| USB power cycle when the Pluto is missing | Logic tested with a simulated Pluto; real power cycle not yet needed |
| Several days of continuous operation | Not yet tested |
| RF quality measured with instruments | Not done |
| Ethernet (W5500) and ADC input (PCM1808) on the encoders | Planned |

## Architecture

```mermaid
flowchart LR
    subgraph SITE["Encoder sites, up to 100 ms round trip"]
        S1["Radio stream<br/>AAC over HTTPS"] --> E1["ESP32-S3 N16R8<br/>10.88.0.11"]
        S2["Radio stream<br/>AAC over HTTPS"] --> E2["ESP32-S3-Zero<br/>10.88.0.12"]
    end

    E1 -- "EDI/TCP 9001<br/>in WireGuard, UDP 51820" --> WG
    E2 -- "EDI/TCP 9002<br/>in WireGuard, UDP 51820" --> WG

    subgraph PI["Raspberry Pi 4 at the transmitter"]
        WG["wg0<br/>10.88.0.1"] --> MUX["ODR-DabMux<br/>ensemble multiplexer"]
        MUX -- "EDI/TCP 13000" --> MOD["ODR-DabMod<br/>OFDM modulator"]
        MOD --> SOAPY["SoapyPlutoSDR<br/>patched: 96 ms reserve"]
    end

    SOAPY -- "USB 2.0<br/>2.048 MS/s IQ" --> PLUTO["ADALM-Pluto<br/>11D, 222.064 MHz"]
    PLUTO -- "cable and attenuators" --> RADIO["DAB+ receiver"]
```

### Inside an encoder

Each board uses both cores. All compressed and decoded audio waits in PSRAM, so a pause in the network is not heard.

```mermaid
flowchart LR
    subgraph C0["Core 0"]
        NET["net task<br/>HTTPS, exact splice<br/>after a reconnect"]
        DEC["decode task<br/>AAC decoder, resampler,<br/>clock drift control"]
        EDI["edi task<br/>AF packets over TCP"]
        VPN["vpn task<br/>WireGuard client"]
    end
    subgraph C1["Core 1"]
        ENC["encode task<br/>FDK AAC-LC, 960 samples<br/>checks and Reed-Solomon"]
    end
    NET -- "AAC ring<br/>320 KB, about 20 s" --> DEC
    DEC -- "PCM ring<br/>1 s" --> ENC
    ENC -- "superframe ring<br/>40 slots, 4.8 s" --> EDI
    EDI --> VPN
    VPN --> OUT["to the Pi"]
```

### Start-up after a power cut

```mermaid
sequenceDiagram
    participant P as Pluto
    participant S as Pi services
    participant E as ESP32 encoders
    Note over P,S: power returns
    P->>S: appears on USB (about 5 s)
    S->>S: Ethernet up (about 15 s)
    S->>S: chrony sets the clock, then ODR-DabMux starts (about 21 s)
    S->>P: pluto-quiet: oscillator off, lowest level
    S->>P: ODR-DabMod starts sending (about 21 s)
    E->>S: WireGuard handshake, EDI connects
    E->>S: audio buffered in the multiplexer (about 26 s)
    Note over S: pluto-watch: no Pluto for 45 s means<br/>the USB ports are power-cycled
```

Times are from one measured cold start, counted from the start of the Pi.

## Hardware

| Qty | Part | Notes |
|---|---|---|
| 1 | Raspberry Pi 4, 2 GB | Wired Ethernet. The modulator takes about 70% of one core. For a Zero 2 W or a design without ESP32, see [Variants](#variants) |
| 1 | ADALM-Pluto (tested: Rev. B, firmware v0.39) | Must be in AD9364 mode, see [step 8](#8-check-the-pluto) |
| 1 | ESP32-S3 board N16R8 (16 MB flash, 8 MB octal PSRAM) | The more comfortable encoder: about 160 KB internal RAM stays free |
| 1 | Waveshare ESP32-S3-Zero (4 MB flash, 2 MB PSRAM) | Also works, but only about 20 KB internal RAM stays free |
| 1 | DAB+ receiver with an antenna socket | For Band III |
| | Attenuators, 50 Ω cable and adapters | Protect the receiver. Choose them for the receiver's maximum input |
| | Good USB power | The Pluto measured 4.3 to 4.8 V here; aim for at least 4.75 V at the Pluto |

One encoder is enough to start; remove the second service from [`pi/dab-v3.mux`](pi/dab-v3.mux) in that case.

## Repository layout

```text
firmware/
  bench.S3.N16R8.v4/     encoder sketch for the ESP32-S3 N16R8
  bench.S3.zero.v4/      encoder sketch for the Waveshare ESP32-S3-Zero
    *.ino                tasks, buffers, serial commands, report
    dabplus.h            superframe checks and Reed-Solomon RS(120,110)
    edi.h                EDI (STI-D) packet writer
    resampler.h          polyphase resampler with fine rate control
    vpn.h                WireGuard client
    secrets.example.h    copy to secrets.h and fill in the Wi-Fi login
    src/fdk/             FDK AAC encoder, DAB+ fork, ported to the ESP32
    src/wireguard/       WireGuard protocol for lwIP
pi/                      everything installed on the Raspberry Pi
tools/                   Python test programs
images/                  photos of the setup
LICENSE                  MIT, for the code of this project
THIRD_PARTY.md           origin and licence of the included code
```

The two sketches differ only in where the codec memory lives, the first Wi-Fi power level and the names they report.

## Raspberry Pi setup from a clean image

Tested with **Raspberry Pi OS Lite (64-bit), Debian 13 "trixie"**, on a Raspberry Pi 4. `odr-dabmux` and `odr-dabmod`
come from the Debian repository. Plain Debian should work too, but the steps assume NetworkManager and `sudo`, which
Raspberry Pi OS Lite already has.

### 1. Write the SD card

In Raspberry Pi Imager choose *Raspberry Pi OS Lite (64-bit)* and set:

- hostname `dabmux`
- user name **`dabmux`** (the service files use `/home/dabmux/dab`; with another name, change them)
- your time zone
- SSH enabled, preferably with a public key

Connect the Pi by Ethernet, leave the Pluto unplugged, and log in:

```bash
ssh dabmux@<pi-address>
```

### 2. Install the packages

```bash
sudo apt update
sudo apt full-upgrade -y
sudo apt install -y chrony git usbutils
sudo apt install -y odr-dabmux odr-dabmod
sudo apt install -y --no-install-recommends \
    build-essential cmake pkg-config \
    libsoapysdr-dev libiio-dev libad9361-dev libiio-utils soapysdr-tools \
    wireguard-tools nftables uhubctl
sudo reboot
```

| Package | Used for | Tested version |
|---|---|---|
| `odr-dabmux` | ensemble multiplexer | 5.1.0 |
| `odr-dabmod` | OFDM modulator with SoapySDR output | 3.0.0 |
| `chrony` | correct time; the Pi has no battery clock | 4.6.1 |
| `libsoapysdr-dev`, `soapysdr-tools` | building and checking the Pluto driver | 0.8.1 |
| `libiio-dev`, `libiio-utils`, `libad9361-dev` | access to the Pluto | 0.26 / 0.3 |
| `build-essential`, `cmake`, `pkg-config`, `git` | building the Pluto driver | |
| `wireguard-tools`, `nftables` | tunnel and its firewall | 1.0.20210914 / 1.1.3 |
| `uhubctl` | power-cycling the USB ports | 2.6.0 |
| `usbutils` | `lsusb` | |

### 3. Copy the project files

```bash
git clone https://github.com/LxRx/easy-dab-tx.git ~/easy-dab-tx
mkdir -p ~/dab ~/src
cp ~/easy-dab-tx/pi/* ~/easy-dab-tx/tools/*.py ~/dab/
chmod +x ~/dab/{dab-vpn,modctl,pluto-quiet,pluto-watch,install-pluto-watch.sh}
```

### 4. Keep the network away from the Pluto

The Pluto also appears as a USB network card. At startup it can take the Pi's only wired profile, and the real Ethernet
port then gets no address. This setting prevents it. **Do it before connecting the Pluto.**

```bash
sudo cp ~/dab/90-pluto-unmanaged.conf /etc/NetworkManager/conf.d/
sudo nmcli general reload conf
nmcli dev status
```

If the Pi is wired, you can also switch Wi-Fi off:

```bash
sudo nmcli radio wifi off
```

### 5. Allow access to the Pluto over USB

```bash
sudo cp ~/dab/53-adi-plutosdr.rules /etc/udev/rules.d/
sudo udevadm control --reload
id -nG | grep -w plugdev
```

If the last command prints nothing, run `sudo usermod -aG plugdev $USER` and log in again.

### 6. Build the patched Pluto driver

[`soapy-pluto-reserve.patch`](pi/soapy-pluto-reserve.patch) applies to SoapyPlutoSDR 0.2.4.
[Why it is needed](#pluto-driver-patch) is explained below.

```bash
cd ~/src
git clone --depth 1 --branch soapy-plutosdr-0.2.4 \
    https://github.com/pothosware/SoapyPlutoSDR SoapyPlutoSDR-reserve
cd SoapyPlutoSDR-reserve
git apply ~/dab/soapy-pluto-reserve.patch
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j2
mkdir -p ~/dab/soapy-reserve
cp libPlutoSDRSupport.so ~/dab/soapy-reserve/
SOAPY_SDR_PLUGIN_PATH=$HOME/dab/soapy-reserve SoapySDRUtil --check=plutosdr
```

The driver is deliberately not installed system-wide; `SOAPY_SDR_PLUGIN_PATH` selects it.

### 7. Start the multiplexer

Edit `~/dab/dab-v3.mux` first: ensemble and service identifiers, labels, country code (`ecc`) and number of services.
The identifiers in the file are test values.

```bash
sudo cp ~/dab/odr-dabmux.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now odr-dabmux
systemctl --no-pager status odr-dabmux
```

### 8. Check the Pluto

Connect the Pluto by its data USB port and wait about 30 s:

```bash
lsusb -d 0456:b673
iio_info -S usb
iio_attr -u usb: -c ad9361-phy altvoltage1 frequency_available
```

The last line must show a lower limit **below 174 MHz** (here: `[46875001 1 6000000000]`). A Pluto in its original
AD9363 mode starts at 325 MHz and cannot reach Band III. To change it, log in to the Pluto (`ssh root@192.168.2.1`
from a PC it is plugged into) and run this, for firmware v0.32 or newer:

```bash
fw_setenv attr_name compatible
fw_setenv attr_val ad9364
fw_setenv compatible ad9364
reboot
```

The Pluto used here was already in this mode, so these commands come from the
[Analog Devices documentation](https://wiki.analog.com/university/tools/pluto/devs/booting) and were not tested in this project.

### 9. Create the WireGuard server

```bash
cd ~/dab
sudo ./dab-vpn init
```

This prints the **Pi public key**, which the encoders need. The private key stays in `/etc/wireguard/wg0.conf`.

When the encoders are at other sites, the router in front of the Pi must forward **UDP port 51820** to the Pi, and the
Pi needs a public address or a dynamic DNS name. Forward nothing else: ports 9001, 9002 and 13000 have no login
of their own and also listen on the local network.

After setting up the encoders in the next chapter, allow each one:

```bash
sudo ./dab-vpn add n16r8  10.88.0.11 <N16R8 public key>
sudo ./dab-vpn add s3zero 10.88.0.12 <S3-Zero public key>
sudo ./dab-vpn status
```

## ESP32-S3 encoders

### Build and upload

1. Install the Arduino IDE and the **esp32** boards package by Espressif (tested: 3.3.12).
2. Install [arduino-libhelix](https://github.com/pschatzmann/arduino-libhelix): download it as ZIP, then
   *Sketch > Include Library > Add .ZIP Library*.
3. In the sketch folder, copy `secrets.example.h` to `secrets.h` and enter your Wi-Fi login. Git ignores `secrets.h`.
4. Replace the placeholder in `STREAM_URL`, near the top of the sketch, with your own station. The stream must be **AAC (ADTS)**: MP3 is not decoded.
   HTTPS certificates are verified.
5. Choose the board settings and upload.

| Setting | ESP32-S3 N16R8 | Waveshare ESP32-S3-Zero |
|---|---|---|
| Board | ESP32S3 Dev Module | Waveshare ESP32-S3-Zero |
| Flash size | 16MB | (fixed) |
| PSRAM | OPI PSRAM | Enabled |
| Partition scheme | 16M Flash (3MB APP/9.9MB FATFS) | Minimal SPIFFS (1.9MB APP with OTA/128KB SPIFFS) |
| USB CDC On Boot | Disabled, when using the UART connector | Enabled |

With `arduino-cli`, from the repository folder:

```bash
arduino-cli compile --fqbn esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,CDCOnBoot=default firmware/bench.S3.N16R8.v4
arduino-cli compile --fqbn esp32:esp32:waveshare_esp32_s3_zero:PSRAM=enabled,PartitionScheme=min_spiffs firmware/bench.S3.zero.v4
```

### Configure over USB serial

Open the Serial Monitor at 115200 baud. Settings are kept in flash.

1. Type `k`. The board shows its public key: give it to the Pi with `dab-vpn add`.
2. Type the `v` line with the Pi's public key, its address and the board's own tunnel address. The board restarts.
3. Type the `e` line with the multiplexer's address inside the tunnel.

```text
k
v <Pi public key> <Pi address or name>:51820 10.88.0.11
e 10.88.0.1:9001
```

The second board uses `10.88.0.12` and port `9002`.

| Command | Effect |
|---|---|
| `e <address>:<port>` / `e off` | send to this multiplexer / stop sending |
| `v <key> <host>:<port> <own address>` / `v off` | set up the tunnel / remove it (restarts) |
| `k` | show this board's public key |
| `b` | switch between 128 and 96 kbit/s; the multiplexer must use the same value. Not saved |
| `a` | afterburner (better quality, more CPU) on or off. Not saved |
| `m` | codec memory: internal RAM or PSRAM. **Do not use PSRAM on the S3-Zero**: it is too slow for real time |
| `d`, `r` | tests: 14 s network stall, fresh stream connection |

Every 10 s the board prints a report. In good operation, `bad`, `underruns`, `dropouts` and `encoder overloads` stay
unchanged, and `EDI` and `VPN` show `connected` and `up`.

## First transmission and automatic start

### Try it by hand first

Connect the cable and attenuators before starting. `dabmod-pluto.ini` starts at the lowest level:

```bash
cd ~/dab
SOAPY_SDR_PLUGIN_PATH=$HOME/dab/soapy-reserve odr-dabmod dabmod-pluto.ini
```

In a second terminal, raise the level in small steps while scanning on the radio. `txgain` runs from 0 (lowest) to 89;
the Pluto's attenuation is 89 − `txgain` dB. Stop at the first level with clean audio:

```bash
~/dab/modctl gain 20
~/dab/modctl
```

With the cable used here, 60 was too weak (the names appeared but the audio broke up) and 70 was clean. Your value depends
on your attenuators. Stop the modulator with Ctrl+C, then run `~/dab/pluto-quiet`: it switches the Pluto's oscillator off.

### Install the service

Write your level into `txgain` in `~/dab/dabmod-service.ini` (the file contains 70), and the channel if you do not use 11D.

> [!CAUTION]
> From here on the Pluto transmits at every start of the Pi.

```bash
sudo cp ~/dab/odr-dabmod.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now odr-dabmod
~/dab/modctl
```

### Install the USB watcher

Sometimes the Pi does not see a Pluto that is already powered. The watcher then switches the USB power off for 8 s:

```bash
sudo bash ~/dab/install-pluto-watch.sh
```

It is written for the Raspberry Pi 4, where **all four USB ports switch together**: do not run the Pi from a USB disk.

### Final check

Switch everything off and on again. The radio should play both services without any help.

## Operation

| Task | Command |
|---|---|
| Modulator state (level, channel, underruns, frames, restarts) | `~/dab/modctl` |
| Change the level until the next start | `~/dab/modctl gain 65` |
| Stop transmitting until the next boot | `sudo systemctl stop odr-dabmod` |
| Stop transmitting for good | `sudo systemctl disable --now odr-dabmod` |
| Multiplexer log | `journalctl -u odr-dabmux -f` |
| Modulator log (kept across reboots) | `tail -f ~/dab/dabmod.log` |
| USB watcher log | `journalctl -u pluto-watch` |
| Tunnel state | `sudo ~/dab/dab-vpn status` |
| Block a lost encoder | `sudo ~/dab/dab-vpn remove <name>` |
| Check the whole ensemble for 60 s | `cd ~/dab && python3 ensemble_test.py 60` |
| Pi temperature and supply warnings | `vcgencmd measure_temp; vcgencmd get_throttled` |

### Network ports on the Pi

| Port | Used by | Reachable from |
|---|---|---|
| UDP 51820 | WireGuard | internet (the only port to forward) |
| TCP 9001, 9002 | ODR-DabMux inputs, EDI | tunnel and local network |
| TCP 13000 | ODR-DabMux output, EDI | local network |
| TCP 12720, 12721 | ODR-DabMux statistics and remote control | Pi only |
| TCP 2121 | ODR-DabMod remote control | Pi only |

Encoders in the tunnel reach only ports 9001 to 9008 and ping. SSH, other tunnel clients and the network
behind the Pi are blocked by the firewall rules that `dab-vpn` creates.

## Variants

> [!NOTE]
> These variants are ideas based on measurements of the main setup and on the documentation of the programs.
> **They have not been built or tested.**

### Everything on the Pi, without ESP32 boards

The ESP32 boards are only needed as *remote* encoders. When the audio is available where the transmitter is, as an internet
stream or from a USB sound card, the Pi can encode it itself with
[ODR-AudioEnc](https://github.com/Opendigitalradio/ODR-AudioEnc). The WireGuard tunnel is then not needed either.

```mermaid
flowchart LR
    S1["Radio stream"] --> A1["ODR-AudioEnc 1"]
    S2["USB sound card"] --> A2["ODR-AudioEnc 2"]
    subgraph PI["Raspberry Pi"]
        A1 -- "EDI/TCP 9001" --> MUX["ODR-DabMux"]
        A2 -- "EDI/TCP 9002" --> MUX
        MUX --> MOD["ODR-DabMod"]
    end
    MOD -- "USB" --> PLUTO["ADALM-Pluto"]
```

Follow the [Pi setup](#raspberry-pi-setup-from-a-clean-image) without step 9, then install the encoder. In Debian 13 it is in
the `non-free` section, because it contains the FDK AAC code:

```bash
sudo apt install -y --no-install-recommends odr-audioenc
```

Run one encoder per service, each with its own multiplexer port:

```bash
# Internet stream
odr-audioenc -v "https://<your-station>/<stream>" -r 48000 -c 2 -b 128 --aaclc -D -e tcp://127.0.0.1:9001

# USB sound card (list the cards with: arecord -l, from the package alsa-utils)
odr-audioenc -d plughw:1,0 -r 48000 -c 2 -b 128 --aaclc -D -e tcp://127.0.0.1:9002
```

`-D` compensates the clock difference between the source and the Pi. For permanent use, start each encoder from its own systemd
service. In `dab-v3.mux`, change `0.0.0.0` to `127.0.0.1` in the `inputuri` lines, so that the inputs are closed to the network.

Both kinds of encoder can be mixed: local services from ODR-AudioEnc and remote ones from ESP32 boards, which still need the tunnel.

### Raspberry Pi Zero 2 W instead of the Pi 4

Possible, but tight. The multiplexer and the tunnel are light; the modulator decides. On the Pi 4 it takes about 70% of one core,
spread over four threads:

| Modulator thread | Load on the Pi 4, one core = 100% |
|---|---|
| FIR filter | 31% |
| Output to the Pluto | 24% |
| OFDM generation | 13% |
| Gain control | 4% |

If one core of the Zero 2 W has about a third of the speed, which is a rough estimate, the modulator needs a little over two of its
four cores, and the filter alone almost fills one. That leaves little margin. For tests on a cable, `enabled=0` under
`[firfilter]` in `dabmod-service.ini` saves the largest part, but the filter cleans the edges of the spectrum and belongs in any
real transmission.

| Point | On the Zero 2 W |
|---|---|
| Memory | 512 MB; the whole Pi 4 system uses about 220 MB without local encoders |
| USB | One port only: the Pluto and the Ethernet adapter need a USB hub, preferably with its own power supply. The signal takes about 66 Mbit/s of the shared USB 2.0 bus |
| USB Ethernet adapter | `90-pluto-unmanaged.conf` ignores the drivers `cdc_ether`, `cdc_ncm` and `rndis_host`. Some adapters use one of them and would get no network. Check with `ls -l /sys/class/net/*/device/driver`, and remove that driver from the file only if the Pluto does not use it (the one here uses `rndis_host`) |
| USB watcher | `pluto-watch` is written for the Pi 4 ports. Do not install it, unless you adapt it to a hub that `uhubctl` can switch |
| Cooling | Add a heat sink; the load is constant |

Before relying on it, let it run for some hours and check that `underruns` in `~/dab/modctl` stays at 0. Local encoders on a Zero 2 W
add to the load, so the Pi 4 is the better choice for a complete Pi-only transmitter.

## Technical details

### Signal and capacity

| Parameter | Value |
|---|---|
| DAB mode | I: 1536 carriers, 1 kHz spacing, 96 ms transmission frame |
| Sample rate | 2.048 MS/s complex |
| Channel | 11D, 222.064 MHz |
| Audio | DAB+ AAC-LC, 48 kHz stereo, 960-sample frames |
| Service bit rate | 128 kbit/s (96 possible) |
| Protection | EEP 3-A, code rate 1/2 |
| Ensemble | "ESP32 DAB Lab", id `0x1fff` (test value) |

An ensemble has 864 capacity units (CU). At EEP 3-A, 128 kbit/s takes 96 CU and 96 kbit/s takes 72 CU, so there is room for
9 services at 128 kbit/s or 12 at 96 kbit/s. The firewall allows eight input ports. Only two services have been run.

### From samples to superframe

| Step | Per 120 ms at 128 kbit/s |
|---|---|
| PCM input | 6 frames of 960 stereo samples (20 ms each) |
| AAC-LC access units | 6, each with its own CRC-16 |
| Superframe with header and Fire code | 110 × 16 = 1760 bytes |
| After Reed-Solomon RS(120,110) | 120 × 16 = 1920 bytes |
| Split into 24 ms frames | 5 × 384 bytes |

The board verifies every superframe (Fire code, access unit table, CRCs and Reed-Solomon) before sending it.

### EDI packets

The encoder sends EDI (ETSI TS 102 693, STI-D) over TCP in the format of ODR-AudioEnc: one AF packet per 24 ms frame, five
packets per superframe.

```mermaid
flowchart LR
    SYNC["AF header, 10 bytes<br/>'AF', length, sequence,<br/>CRC flag, 'T'"] --> PTR["*ptr, 16 bytes<br/>protocol DSTI"]
    PTR --> DSTI["dsti, 10 bytes<br/>frame counter"]
    DSTI --> SS["ss 01, 11 bytes + data<br/>stream id<br/>384 bytes of superframe"]
    SS --> ODRA["ODRa, 12 bytes<br/>peak levels L and R"]
    ODRA --> ODRV["ODRv, every 10 s<br/>version, uptime"]
    ODRV --> PAD["padding to 8 bytes"]
    PAD --> CRC["CRC-16<br/>2 bytes"]
```

All numbers are big-endian and tag lengths are in bits. A normal packet is 452 bytes, which makes 151 kbit/s per service
before the TCP and WireGuard overhead.

### Buffers and delay

| Buffer | Size | Purpose |
|---|---|---|
| Encoder, compressed stream | about 20 s; starts at 12 s, holds 1.5 to 16 s | pauses of the internet stream |
| Encoder, superframes | 4.8 s | pauses between encoder and Pi |
| ODR-DabMux input | 320 frames (7.7 s), starts at 160 (3.8 s) | pauses between encoder and Pi |
| Pluto driver | 96 ms | late USB writes |

Most of the total delay is the 12 s and 3.8 s of pre-buffering: expect at least 16 s behind the original stream.

- **Clock drift between stream and encoder:** the resampler changes its ratio by up to ±500 ppm to keep the buffer level steady.
- **Stream reconnects:** the new connection repeats a few seconds of audio. The board looks for the last 64 bytes it already
  has and continues exactly there.
- **Distance:** the ESP32's 5760-byte TCP send buffer limits the throughput over long distances. One service is fine
  below 100 ms round trip and fails near 300 ms.

### Tunnel

Each encoder is a WireGuard client with its own key pair, created on the board; the private key is never printed (it is
stored unencrypted in the flash). The clock is set by NTP first, because WireGuard rejects handshakes with an old time.
A keepalive every 25 s holds the router's NAT entry open. After 20 s without an answer the board looks up the Pi's name
again, so a changing public address is found.

### Measured encoder load

128 kbit/s, afterburner on. The time budget is 20 ms per frame. Short runs of the firmware generations v2.1 to v4.

| | ESP32-S3 N16R8 | ESP32-S3-Zero |
|---|---|---|
| Codec memory | octal PSRAM | internal RAM |
| Average encode time | 16.5 to 17.3 ms | 12.5 to 16.3 ms |
| Lowest free internal RAM | 157 KB | about 20 KB |

Single frames above 20 ms are absorbed by the buffers; the reported `encoder overloads` must stay at 0. A 26-minute run through
the tunnel gave about 13,300 superframes per board with no damaged superframe and no dropout.

### Pluto driver patch

ODR-DabMod writes in bursts of 96 ms, and the original driver had nothing in reserve: one late write left a gap in the signal,
and nobody noticed, because the driver did not report it. The patch for SoapyPlutoSDR 0.2.4

- queues 3 silent buffers (96 ms) ahead of the signal and uses 8 kernel buffers;
- reads the underflow flag of the Pluto's DAC and reports it, so the `underruns` counter of the modulator is real;
- returns a proper error when the Pluto disappears. The original returned a positive number, which looked like success, and the
  modulator hung instead of restarting.

In a test with five forced 60 ms stalls, the signal had extra gaps without the reserve and none with it. `PLUTO_TX_RESERVE`
(0 to 5 buffers) changes the size.

### Services on the Pi

```mermaid
flowchart TD
    CHR["chrony<br/>network time"] --> MUX["odr-dabmux.service"]
    NM["NetworkManager<br/>ignores the Pluto's USB network"] --> WG["wg-quick@wg0"]
    NM --> MUX
    MUX --> Q1["pluto-quiet<br/>output off, lowest level<br/>no Pluto: again after 5 s"]
    Q1 -- "Pluto answers" --> MOD["odr-dabmod.service<br/>on air"]
    MOD -- "stop or failure" --> Q2["pluto-quiet<br/>output off"]
    W["pluto-watch.service"] -- "no Pluto for 45 s:<br/>USB power off for 8 s" --> USB["USB ports"]
    USB --> Q1
```

`pluto-quiet` runs before each start and after each stop, because the Pluto's oscillator otherwise stays on.

## Test tools

Python 3; only `iq_test.py` needs NumPy.

| Program | Purpose |
|---|---|
| `edi_test.py [seconds] [port ...]` | stands in for ODR-DabMux: receives the encoders and checks every packet, CRC and superframe |
| `ensemble_test.py [seconds]` | on the Pi: checks the finished ensemble, labels and buffer levels |
| `iq_test.py <file>` | an independent DAB receiver for IQ files: modulation quality, FIC and every superframe |

To test the modulator without any radio, write a few seconds of IQ samples to memory. Stop the modulator with Ctrl+C after
about 10 s, because it writes 16 MB per second:

```bash
sudo apt install -y python3-numpy
cd ~/dab
odr-dabmod dabmod-file.ini
python3 iq_test.py /dev/shm/ofdm.iq
rm /dev/shm/ofdm.iq
```

## Troubleshooting

| Symptom | Likely cause and remedy |
|---|---|
| Pi has no network when the Pluto is connected at startup | `90-pluto-unmanaged.conf` is missing: [step 4](#4-keep-the-network-away-from-the-pluto) |
| `pluto-quiet: no Pluto on USB` repeats in the log | Pluto still starting (30 s), power or cable problem, or the udev rule is missing |
| Pluto disappears from USB now and then (`sudo dmesg -w`) | Supply voltage or cable; use a better USB supply |
| Radio shows the names but audio breaks up | Signal too weak: raise `txgain` in small steps or use less attenuation |
| Radio finds nothing | Check `modctl` (channel, frames counting), the AD9364 mode and the cable |
| Ensemble received, one service silent | The board's report: `EDI` and `VPN` lines; `dab-vpn status` on the Pi |
| Multiplexer input shows `Unstable` | Counts past glitches, often from the start; clears after about 30 minutes without one |
| No sound after pressing `b` | Board and `bitrate` in `dab-v3.mux` must match |
| S3-Zero cannot log in to Wi-Fi | Some boards fail at full power; the sketch starts at 11 dBm for this reason |
| `PSRAM not found` | Wrong PSRAM setting under *Tools* |

## Photos

| N16R8 encoder | S3-Zero encoder |
|---|---|
| <img src="images/encoder-n16r8.jpg" width="300" alt="ESP32-S3 N16R8 board"> | <img src="images/encoder-s3zero.jpg" width="300" alt="ESP32-S3-Zero board"> |

Both services on the radio:

| Ensemble name | Channel | Bitrate |
|---|---|---|
| <img src="images/radio-s3zero-ensemble.jpg" width="240" alt="Radio showing service S3-Zero, ensemble ESP32 DAB Lab"> | <img src="images/radio-s3zero-channel.jpg" width="240" alt="Radio showing service S3-Zero, 11D 222.064 MHz"> | <img src="images/radio-s3zero-bitrate.jpg" width="240" alt="Radio showing service S3-Zero, stereo 128 kbit/s"> |
| <img src="images/radio-n16r8-ensemble.jpg" width="240" alt="Radio showing service N16R8, ensemble ESP32 DAB Lab"> | <img src="images/radio-n16r8-channel.jpg" width="240" alt="Radio showing service N16R8, 11D 222.064 MHz"> | <img src="images/radio-n16r8-bitrate.jpg" width="240" alt="Radio showing service N16R8, stereo 128 kbit/s"> |

Video, 15 seconds: [tuning the radio to the S3-Zero service](images/radio-tuning.mp4).

## Roadmap

- Long-term run over several days
- Encoders over the real internet
- Ethernet with W5500 instead of Wi-Fi
- Analogue input with a PCM1808 ADC
- Four to eight services
- Web configuration on the Pi
- Measured spectrum, then filter and amplifier (with a licence)

## Credits

- **[LxRx](https://github.com/LxRx)**: project idea, system requirements, hardware, and all testing on the boards, the
  transmitter and the radio.
- **[Claude](https://claude.com/claude-code)** (Anthropic's AI assistant, used through Claude Code): design help, encoder
  firmware, Raspberry Pi scripts, test tools, Pluto driver patch and this documentation, written together with LxRx.
- **[Opendigitalradio](https://www.opendigitalradio.org/)**: ODR-DabMux and ODR-DabMod, which the transmission chain relies on.
- The authors of the other libraries and drivers used here, listed in [THIRD_PARTY.md](THIRD_PARTY.md).

## Licences

The code written for this project is under the [MIT licence](LICENSE). This does not cover `firmware/*/src/` and
`pi/soapy-pluto-reserve.patch`, which keep their own licences: see [THIRD_PARTY.md](THIRD_PARTY.md). Two points matter most:

- **AAC is covered by patents.** The FDK AAC licence grants no patent rights.
- **Do not publish compiled firmware** without checking the licences first. The FDK AAC licence and the licence of the
  separately installed decoder library may not allow one combined binary.
