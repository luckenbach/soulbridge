# Adds a "merged" target: one image (bootloader, partitions, boot_app0 and app) that
# flashes at offset 0x0. Release assets are built with it:
#   pio run -e esp32c5 -t merged   ->  .pio/build/esp32c5/soulbridge-esp32c5.bin
Import("env")

board = env.BoardConfig()
out = "$BUILD_DIR/soulbridge-${PIOENV}.bin"
images = []
for offset, path in env.get("FLASH_EXTRA_IMAGES", []):
    images += [offset, path]
images += ["$ESP32_APP_OFFSET", "$BUILD_DIR/${PROGNAME}.bin"]

env.AddCustomTarget(
    name="merged",
    dependencies="$BUILD_DIR/${PROGNAME}.bin",
    actions=[
        '"$PYTHONEXE" "$UPLOADER" --chip %s merge-bin -o "%s" --flash-mode %s --flash-size %s %s'
        % (board.get("build.mcu"), out, "${__get_board_flash_mode(__env__)}",
           board.get("upload.flash_size", "4MB"), " ".join('"%s"' % i for i in images)),
    ],
    title="Merged image",
    description="Bootloader, partitions and app as one image for offset 0x0",
)
