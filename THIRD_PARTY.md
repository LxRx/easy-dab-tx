# Third-party software

The MIT licence in `LICENSE` covers the code written for this project, not the parts listed here.

## Included in this repository

| Part | Origin | Licence | Changes |
|---|---|---|---|
| `firmware/*/src/fdk/` | [Opendigitalradio/fdk-aac](https://github.com/Opendigitalradio/fdk-aac), branch `dabplus`, commit `3eab236` | FDK AAC licence: `src/fdk/NOTICE`. No patent licence | Third-Party Modified Version of the Fraunhofer FDK AAC Codec Library for Android. Changes and date: `src/fdk/PORTING.txt` |
| `firmware/*/src/wireguard/` | [droscy/esp_wireguard](https://github.com/droscy/esp_wireguard) 0.4.9 | BSD 3-Clause: `src/wireguard/LICENSE` | `wireguardif.c`: the tunnel uses the board's default network, Wi-Fi or Ethernet |
| `pi/soapy-pluto-reserve.patch` | changes to [SoapyPlutoSDR](https://github.com/pothosware/SoapyPlutoSDR) 0.2.4 | LGPL 2.1, as the original | reserve buffers, underflow reports, error code |

## Needed, but not included

| Part | Licence |
|---|---|
| [arduino-libhelix](https://github.com/pschatzmann/arduino-libhelix), AAC decoder | its `License.txt` is the GPL version 3; the Helix decoder inside also has its own RealNetworks terms |
| [Arduino core for the ESP32](https://github.com/espressif/arduino-esp32) | LGPL 2.1 and others |
| [ODR-DabMux](https://github.com/Opendigitalradio/ODR-DabMux), [ODR-DabMod](https://github.com/Opendigitalradio/ODR-DabMod) | GPL 3 |

## Notes

- AAC encoding and decoding can require patent licences, independent of the copyright licences above.
- The FDK AAC licence is generally considered incompatible with the GPL. Publishing this source code does not combine them,
  but a compiled firmware contains both the encoder and the decoder library. Do not publish compiled firmware before
  this has been settled.
