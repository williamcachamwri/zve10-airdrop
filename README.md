# ZV-E10 AirDrop

[Tiếng Việt](README.vi.md)

Send a JPEG directly from the SD card in a **first-generation Sony ZV-E10** to an iPhone using AirDrop. The camera discovers nearby receivers and transfers the original file over peer-to-peer Wi-Fi. Once the camera is set up, the transfer works without a computer or a Wi-Fi router.

> **Experimental developer project.** Tested on a first-generation ZV-E10 running camera firmware 2.02 with Broadcom BCM4339A0 firmware 6.37.39.113. Do not use these patches on the ZV-E10 II or other firmware versions. This repository contains source code only. It requires a compatible camera plugin for the on-camera interface.

## What works

The camera has sent a **13 MB JPEG to an iPhone running iOS 26**. The fastest upload took **11.1 seconds**. The full send took about **14 seconds** including thumbnail generation, connection setup and the wait for acceptance. Opening the AirDrop page and scanning took additional time.

| Receiver | Sender configuration | Upload time | Average throughput |
| --- | --- | ---: | ---: |
| iPhone, iOS 26 | T-paced | 18.604 s | 0.701 MB/s |
| iPhone, iOS 26 | T-paced | 16.605 s | 0.785 MB/s |
| iPhone, iOS 26 | Y-24, adaptive rate | 11.088 s | 1.176 MB/s |
| Windows, NekoDrop | Y-24, adaptive rate | 52.940 s | 0.246 MB/s |

All four completed runs used the same 13,043,180-byte JPEG. Timing ends when the receiver returns HTTP 200 for `/Upload`. Some Windows connection attempts timed out before TLS. The faster configuration has only one completed iPhone upload in this sample. The latest receiver-label change still needs a separate on-camera benchmark.

**Why is 10 MB/s still out of reach?** The test radio used 5 GHz channel 149 with an 80 MHz channel width. The sender currently requests up to 24 Mb/s for large data frames under good conditions. That puts the raw ceiling at 3 MB/s before airtime overhead, retries and AWDL scheduling. Reaching 10 MB/s would require at least 80 Mb/s of useful data. Higher fixed rates produced inconsistent results. Transmit aggregation and Block Ack still need verification on this firmware.

See the [benchmark methodology](BENCHMARK.md) and [radio analysis](RADIO.md) for details in Vietnamese.

## What came from Nikon ZR AirDrop?

This port builds on [kaconAh’s zr-airdrop for the Nikon ZR](https://github.com/kaconAh/zr-airdrop). We adapted its [protocol helpers](research/zr-airdrop-src/ad_proto.c) for mDNS discovery, binary property lists, cpio and dvzip, and its Linux port of [OWL](https://github.com/seemoo-lab/owl). Both projects send a JPEG directly from a camera using the same discovery, consent and upload sequence.

| | Nikon ZR reference | Sony ZV-E10 port |
| --- | --- | --- |
| Camera platform | AArch64 Linux, C2.00 | ARMv7 Cortex-A5, Linux 3.0.27, 2.02 |
| Wi-Fi | BCM43455, brcmfmac | BCM4339A0, bcmdhd, Sony-specific RAM patch |
| TLS | OpenSSL | BearSSL |
| Documented hardware transfer | JPEG to a MacBook in upstream build pt181 | JPEG to an iPhone running iOS 26 |

These are separate hardware tests. Neither project measured both cameras under the same conditions. Sony-specific work includes radio initialization, transmit pacing and recovery, receiver labels and the EXIF-to-JPEG 2000 preview path.

## Choosing the right receiver

A 12-character mDNS service ID can belong to an iPhone, a Mac or a Windows computer running compatible software. It can also change between sessions. The scanner now waits for a name or model from `/Discover` and adds the last four hexadecimal digits of the IPv6 address to help distinguish similar names.

**On plugin v8, use the individual “Send >” action next to the intended receiver.** Group send can include every discovered device by default. The updated plugin source starts with new receivers unselected. Replacing the SD card client alone leaves v8's group selection behavior unchanged.

Names and address suffixes are only hints. The experimental TLS client accepts self-signed certificates without verifying a trusted chain. The receiver can see the filename and preview before accepting. Use non-sensitive test images and trusted nearby devices.

## How a transfer works

1. Bluetooth Low Energy helps nearby receivers discover the sender. [OWL](research/zr-airdrop-src/owl) follows the Apple Wireless Direct Link (AWDL) channel schedule and provides an IPv6 interface named `awdl0`.
2. The [client](research/zve10-airdrop/client) finds services over mDNS, connects over TLS and requests a device name through `/Discover`.
3. When the JPEG contains a usable EXIF thumbnail, the client converts it to JPEG 2000 and includes it in `/Ask`. The receiver chooses whether to accept.
4. After acceptance, the client streams the original JPEG in a cpio archive using dvzip stored blocks. It reports success after the final HTTP 200 response.

## Build and test

Use Python 3.12 or newer, a host C compiler and Pillow with JPEG 2000 support. The commands below were tested on Windows with Python 3.13, Zig 0.17.1 and MSYS2 GCC. Set `CC` if the host compiler is unavailable as `cc`. Run from the repository root.

```sh
python -m pip install ziglang==0.17.1 cryptography pillow
python research/zve10-airdrop/owl/build_owl.py
python research/zve10-airdrop/client/build_airdrop.py
python -m ziglang cc -target arm-linux-musleabi -static -mcpu=cortex_a5 -O2 -s -D_GNU_SOURCE research/zve10-airdrop/tools/zve10_ad_probe.c -o research/zve10-airdrop/tools/zve10_ad_probe.elf
```

The first client build downloads BearSSL 0.6 and OpenJPEG 2.5.2, checks the source archives against pinned SHA-256 hashes and generates a local TLS identity. **Keep `client_cert.h` and the client ELF private.** Both contain the private key.

Run the host tests after building the client. The preview test uses the downloaded OpenJPEG sources and generated headers.

```sh
python tests/test_airdrop_owl_protocol.py
python tests/test_airdrop_receiver.py
python tests/test_airdrop_module_wait.py
python tests/test_airdrop_preview.py
```

### Wi-Fi firmware

The [firmware builder](research/zve10-airdrop/fw_patch) requires your own matching stock `bcm4339.bin` and an Arm GNU Embedded toolchain in `PATH` or `ARM_NONE_EABI_BIN`. It rejects a stock image with an unexpected SHA-256 digest.

```sh
python research/zve10-airdrop/fw_patch/build_fw.py --stock-fw PATH_TO_LOCAL_BIN
```

The three Linux executables are stripped, statically linked ARM soft-float musl binaries. Keep each SD asset below 1 MiB. The patched Wi-Fi image is intended for loading into radio RAM. Never overwrite system firmware or startup libraries.

### Camera integration

[The AirDrop integration](src/zvp_airdrop.c) depends on the runtime and hardware abstraction layer from [ZVE10-Plugin](https://github.com/williamcachamwri/ZVE10-Plugin). The full UI, USB dependencies and plugin loader are outside this repository. The SD sync script requires camtool, PMCA and a running compatible plugin. Inspect the individual camera before deployment, run USB commands one at a time and verify file sizes and hashes after reloading from SD. Do not build the preload library with Zig.

## Known limitations

- Discovery can take longer when another receiver times out during `/Discover`. First-send responsiveness still needs testing across cold starts.
- Host tests cover preview encoding and orientation. Actual preview rendering depends on the receiver and iOS version.
- Measurements cover outbound JPEG transfers. MacBook performance, RAW files, video and receiving files on the camera remain unverified.
- This project does not ship Sony firmware, driver binaries, personal photos, camera logs or a ready-to-install bundle.

## Credits and license

The original [zr-airdrop code](https://github.com/kaconAh/zr-airdrop/blob/main/NOTICE.md) is GPL-2.0-or-later. Its OWL port derives from [jedbillyb/owl](https://github.com/jedbillyb/owl/tree/b18e466e7d15af818e93e4e0de8cb92f9264293d) and carries separate notices, including the [libsodium ISC license](research/zr-airdrop-src/owl/libsodium-ISC.txt) for SipHash.

Based on [ZVE10-Plugin](https://github.com/williamcachamwri/ZVE10-Plugin) and [OWL](https://github.com/seemoo-lab/owl), with technical references from [Nexmon](https://github.com/seemoo-lab/nexmon) and NekoDrop. See [GPLv3](LICENSE) and the copyright notices in individual files. TJpgDec by ChaN comes from [LVGL](https://github.com/lvgl/lvgl/tree/7f07a129e8d77f4984fff8e623fd5be18ff42e74/src/libs/tjpgd). BearSSL and OpenJPEG retain their respective licenses.

This independent project is unaffiliated with Sony and Apple.
