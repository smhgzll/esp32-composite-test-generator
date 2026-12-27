#!/bin/sh
# Runs the real firmware binary in Espressif's QEMU (idf_tools.py install
# qemu-xtensa). Serial port: socket://localhost:5555, for example
#   python3 pc/cvbs.py --port socket://localhost:5555 cmd bench
# The watchdogs are off because emulated time is too uneven for them.
# With "-icount 2" every instruction takes 4 ns, so "cycles" are instructions.
set -e
cd "$(dirname "$0")/../esp32"
PIO=${PLATFORMIO_CORE_DIR:-$HOME/.platformio}
QEMU=$(command -v qemu-system-xtensa || ls -d "$HOME"/.espressif/tools/qemu-xtensa/*/qemu/bin/qemu-system-xtensa | tail -1)
IMG=${TMPDIR:-/tmp}/cvbs-qemu-${PORT:-5555}.bin
B=.pio/build/qemu
pio run -s -e qemu
python3 "$PIO/packages/tool-esptoolpy/esptool.py" --chip esp32 merge_bin --fill-flash-size 4MB -o "$IMG" \
  0x1000 $B/bootloader.bin 0x8000 $B/partitions.bin \
  0xe000 "$PIO/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin" 0x10000 $B/firmware.bin >/dev/null
exec "$QEMU" -nographic -machine esp32 \
  -global driver=timer.esp32.timg,property=wdt_disable,value=true -drive "file=$IMG,if=mtd,format=raw" \
  -serial tcp::${PORT:-5555},server,nowait -monitor none "$@"
