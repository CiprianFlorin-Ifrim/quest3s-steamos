# Bluetooth and a gamepad (task 37)

## Need

SteamOS on the Quest 3S has no input device. Steam's first-run setup stops on its first page ("plug in a controller"), and the Steam client and SteamVR cannot be used. The user has the headset and a Bluetooth gamepad, but not the Quest's controllers. So the first input is a Bluetooth gamepad, paired from Steam as on the Frame. The Quest controllers (task 17) follow in their own design: they reach the headset through Meta's own radio (SyncBoss), not Bluetooth.

## What the headset has

- **Chip:** Qualcomm QCA6490 (Wi-Fi and Bluetooth), device tree node `bt_qca6490` (`compatible = "qcom,qca6490"`), with its reset, software control and power rails.
- **Power:** Meta's `btpower` module (`drivers/bluetooth/btpower.c`, loaded from vendor_dlkm) owns those rails and pins and serves `/dev/btpower`. Its ioctl `BT_CMD_PWR_CTRL` (0xbfad) with argument 1 powers the chip on, 0 off.
- **UART:** `/dev/ttyHS0`, the port Meta's Bluetooth HAL (`android.hardware.bluetooth@1.0-impl-qti.so`) opens.
- **Firmware:** `/vendor/bt_firmware/image/`: `hpbtfw20.tlv`, `hpbtfw21.tlv` (patches), `hpnv20.bin`, `hpnv20g.bin`, `hpnv21.bin`, `hpnv21g.bin` (NVM configuration, two variants per chip version: the `g` files are for the chips from a second foundry). These are the names mainline Linux uses for this chip generation.
- **On Android**, Meta's HAL powers the chip through `btpower`, loads the patch and the NVM over the UART itself, and gives the HCI to Android's Bluetooth stack.

## What SteamOS has

- **Kernel (our build of Meta's 5.10):** BlueZ's core and the Qualcomm UART driver are built in (`CONFIG_BT_HCIUART_QCA`, `CONFIG_BT_QCA`), with HID over Bluetooth and uhid. Its `hci_qca` knows the QCA6390 (`htbtfw*.tlv`), not this chip. Mainline Linux supports it as `QCA_WCN6855`.
- **The Frame's image:** BlueZ 5.79 (`bluetooth.service`, `btattach`, `bluetoothctl`), as on the Frame, and Steam's own Bluetooth settings and pairing screens, which talk to BlueZ over D-Bus.
- Nothing attaches the chip, so there is no `hci0`.

## Design

1. **Kernel: backport this chip's support into `hci_qca` and `btqca`** (built in, so the vendor modules' interfaces do not change; the CRC gate must still pass), from mainline 6.6:
   - a soc type `QCA_WCN6855`, handled as `QCA_QCA6390` is in our 5.10 code, with mainline's three additions for it: read the firmware build info, turn the chip's logging off, an HCI reset after the NVM;
   - the firmware names `qca/hpbtfw%02x.tlv` and `qca/hpnv%02x.bin`, and the `g` variant where the chip's soc id says so (as Meta's HAL chooses; see the open item);
   - the attach path without a device tree node (line discipline, `btattach`): `hci_qca` assumes the oldest chip (ROME) there. A parameter of the built-in driver, `hci_uart.qca_soc=wcn6855` on the kernel command line, selects the chip. Power stays with `btpower`.
2. **SteamOS: `q3s-bluetooth.service`**, before `bluetooth.service`:
   - power the chip on through `/dev/btpower` (a small tool, `q3s-btpower on|off`), and off when the service stops;
   - `btattach -B /dev/ttyHS0 -P qca -S 115200`; `hci_qca` then loads the firmware and switches the UART to 3 Mbit/s.
   - The firmware is found through links in the root image, `/usr/lib/firmware/qca/hp*` to `/vendor/bt_firmware/image/hp*`: Meta's files stay on the headset and are not copied into the image.
3. **Pairing and use:** BlueZ and Steam as on the Frame: the gamepad is paired from Steam's Bluetooth settings (or `bluetoothctl`), and Steam Input reads it through hidraw and evdev.

Open item, to settle before the kernel change: which NVM the chip takes (`hpnv21.bin` or `hpnv21g.bin`) and its soc id, from the log of Meta's HAL on Android.

## Verification

- **G1, kernel.** The CRC gate shows no change for the vendor modules; the kernel boots as before.
- **G2, controller.** `hci0` appears; the kernel log shows the patch and the NVM that Meta's HAL uses, and "QCA setup on UART is completed"; `bluetoothctl show` reports the controller powered.
- **G3, scan and pair.** A scan lists nearby devices; the user's gamepad, in pairing mode, pairs and connects, and an input device appears for it.
- **G4, Steam.** The gamepad moves through Steam's first-run setup on the headset. Only the user's confirmation counts.
- **G5, no regression.** The boot time, the boot logo, the session and tracking are as before; the headset returns to Android, and Bluetooth still works on Android.
