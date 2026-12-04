# Samsung Galaxy Book6 webcam driver for Linux

This project makes the built-in webcam work on the **Samsung Galaxy Book6 and Book6 Pro**, the models with Intel Core Ultra series 3 "Panther Lake" processors.

Without it, the camera is missing on Linux and video calls report "camera not found". The camera is a **SmartSens SC200PC** sensor (ACPI ID `SSLC2000`) on Intel's IPU7 camera hardware, and mainline Linux has no driver for that sensor.

> **Which project should you use?**
> - **Best picture:** [z4ziggy/galaxybook6-ultra-camera](https://github.com/z4ziggy/galaxybook6-ultra-camera), the maintained fork of Marco Glauser's project, for the Book6 Ultra and Pro. It runs the camera through the IPU7 hardware image processor with Samsung's tuning, so it has hardware noise reduction and calibrated colour. On a Book6 Pro it showed about half the colour noise of this driver at the same brightness. It needs Intel's camera software and Samsung's Windows driver files, and currently targets Ubuntu, with any kernel that has the staging IPU7 driver.
> - **This project:** a lightweight, fully open-source driver. Images are processed by libcamera on the GPU. It needs no closed-source parts, works on any distro with DKMS, and shows up as a normal 1080p camera. Power use is about the same as the hardware-ISP path. At 1080p, battery draw rose by about 1.1 W with this driver and 0.8 W with the hardware ISP. The picture is grainier in dim light.
>
> Use one or the other, not both: they install the same kernel modules.

The project has two parts:

- **`sc200pc`:** a V4L2 sensor driver. Its register sequence comes from the vendor Windows driver; exposure, gain, black level and frame timing were measured on real hardware.
- **Patched `ipu-bridge`:** adds the sensor to Intel's IPU bridge so the kernel can wire it up.

## Requirements

- **The SC200PC sensor.** Some Book6 firmware also lists `OVTI08F4` (OV08F40) entries, but they're disabled placeholders. Check which sensor your laptop has:
  ```sh
  cat /sys/bus/acpi/devices/SSLC2000:00/status   # 15 = SC200PC present (supported)
  ```
- A kernel that provides the `intel_ipu7` and `intel_ipu7_isys` modules. The Ubuntu 26.04 kernels have them; check yours with `modinfo intel_ipu7`.
- Kernel headers for every kernel you boot.
- libcamera 0.7 or newer, with its PipeWire plugin. `make install` installs these and DKMS on Debian/Ubuntu (apt) and Fedora (dnf); on other distros install them first.
- Internet access while building: the `ipu-bridge.c` source matching your kernel is downloaded from kernel.org.

## Tested on

- Galaxy Book6 Pro with Ubuntu 26.04, running XanMod kernel 7.2.15 and libcamera 0.7.0.
- The modules also build on Ubuntu's stock 7.0 kernel and on XanMod 7.3.x. Running on those kernels is not tested yet.

## Install

```sh
git clone https://github.com/z4ziggy/galaxybook6-camera
cd galaxybook6-camera
sudo make install
sudo reboot
```

If another package already installs its own `ipu-bridge` or `sc200pc` through DKMS (for example the Book5 webcam fix from [samsung-galaxy-book-linux-fixes](https://github.com/Andycodeman/samsung-galaxy-book-linux-fixes), or one of the related projects below), uninstall it first; `make install` stops if it finds one. Intel's `vision-driver` isn't needed on the Book6.

DKMS rebuilds the modules automatically whenever you install a new kernel. With Secure Boot enabled, DKMS signs the modules with your MOK key; enroll the key when prompted.

## Check that it works

```sh
cam -l                                    # should list the internal front camera
sudo dmesg | grep sc200pc                 # should show "chip id 0x0b71"
```

Then open GNOME **Camera** (Snapshot), or start a video call.

- **Firefox:** open `about:config` and set `media.webrtc.camera.allow-pipewire` to `true`, then restart Firefox.
- **Chrome:** at `chrome://flags`, enable "PipeWire Camera support".

## Uninstall

```sh
sudo make uninstall
sudo reboot
```

This also restores the original `ipu-bridge` module.

## Limitations

- **Basic image processing.** Images go through libcamera's software processing, not Intel's hardware image processor, so there is no hardware noise reduction or calibrated colour. Expect visible grain in dim rooms.
- **Lower frame rate in low light.** In dim light the frame rate drops from 30 fps to as low as 15 fps, so the sensor can expose longer instead of adding gain.
- **One resolution.** The sensor runs a single mode, 1928×1088 at up to 30 fps; libcamera scales it to the size an app asks for.

## Files

| File | Purpose |
|---|---|
| `sc200pc.c`, `regs.inc` | Sensor driver and its init register table |
| `Makefile` | `make` fetches and patches `ipu-bridge.c` and builds both modules. `make install` and `make uninstall` also handle DKMS. |
| `Kbuild`, `dkms.conf` | Kernel module list and DKMS configuration |
| `libcamera/sc200pc.yaml` | libcamera tuning file (black level 64), installed to `/etc/libcamera/ipa/simple/` |

## Related projects

Other projects for the same sensor:

- [Jabbslad/sc200pc-linux](https://github.com/Jabbslad/sc200pc-linux): a similar software-ISP approach for the Book6 Pro, packaged for Arch (AUR).
- [Jabbslad/sc200pc-ipu7-psys](https://github.com/Jabbslad/sc200pc-ipu7-psys): uses the IPU7 hardware ISP through Intel's camera HAL.
- [z4ziggy/galaxybook6-ultra-camera](https://github.com/z4ziggy/galaxybook6-ultra-camera): Book6 Ultra and Pro, using the hardware ISP with Samsung's tuning (Ubuntu 26.04). It is the maintained fork of [MarcoGlauser/galaxybook6-ultra-camera](https://github.com/MarcoGlauser/galaxybook6-ultra-camera).

## License

GPL-2.0, same as the Linux kernel.
