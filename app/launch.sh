#!/bin/sh
progdir=`dirname "$0"`
cd "$progdir"
export LD_LIBRARY_PATH=/usr/trimui/lib

# the pen does not count as a button press, so keep the device from sleeping while drawing
echo 1 > /tmp/stay_awake

./mangadraw > log.txt 2>&1

rm -f /tmp/stay_awake
