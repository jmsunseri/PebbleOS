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
```

The same applies to `pbl image_resources --force-console`.

## Options

```{pbl-command} image_recovery
```
