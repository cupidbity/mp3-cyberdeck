#!/bin/zsh
# Wrapper for this project's isolated PlatformIO toolchain.
# The board needs Arduino-ESP32 core 3.x (pioarduino) which needs Python 3.10+,
# so we use a dedicated venv at ~/.pio-py312 instead of the default ~/.platformio
# Python 3.9 install. The DYLD var points that Python at Homebrew's fixed libexpat.
#
# Usage:  ./pio.sh run                                  # build
#         ./pio.sh run -t upload --upload-port /dev/cu.usbmodem1101   # flash
#         ./pio.sh device monitor                       # serial monitor
export DYLD_LIBRARY_PATH=/opt/homebrew/opt/expat/lib
exec /Users/cupidity/.pio-py312/bin/pio "$@"
