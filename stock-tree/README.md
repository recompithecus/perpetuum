# Stock device trees of the Galaxy Tab S9 Ultra Wi-Fi (SM-X910)

These four trees are reconstructed, not captured from Android. They are the
inputs of `devices/handoff/test` for `gts9uwifi`.

- Source: Samsung's `vendor_boot` and `dtbo`, firmware X910XXS5CYG1 (Android 15)
- `b0`, `b2`: the SoC tree in `vendor_boot`. `o0`, `o1`: the overlay in `dtbo`
- `/memory`, the initrd bounds and the boot arguments come from a Linux boot on
  the tablet. Only the boot arguments that the handoff keeps are in them
