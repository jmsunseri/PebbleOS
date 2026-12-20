# `pbl image_recovery`

Write a recovery firmware (PRF) image over the serial console. By default
it writes the build's own firmware, so configure a `prf` build with
{doc}`configure` first, or pass `--file`.

```shell
pbl -b build-prf image_recovery --tty /dev/ttyACM0
```

When the console is a USB CDC ACM port on an SF32LB52 watch, pass
`--force-console` so `pbl` uses the console imaging protocol instead of
`sftool` over the debug UART:

```shell
pbl -b build-prf image_recovery --force-console --tty /dev/ttyACM0
pbl -b build-prf image_resources --force-console --tty /dev/ttyACM0
```

On Linux the CDC ACM port is `/dev/ttyACM*`. A udev rule can give a watch a
stable name, for example for IB-01 (`1209:1b01`):

```udev
SUBSYSTEM=="tty", ATTRS{idVendor}=="1209", ATTRS{idProduct}=="1b01", SYMLINK+="ib01-console", MODE="0660"
```

On macOS the port is `/dev/cu.usbmodem*`; with a SoC unique ID the port name
includes the device serial number, so it stays the same across USB ports.

## Options

```{pbl-command} image_recovery
```
