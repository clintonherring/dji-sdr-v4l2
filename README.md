# dji-sdr-v4l2

Linux V4L2 driver for the DJI SDR video receiver in camera mode.

The receiver appears as USB `2ca3:0021` (`pigeon`). Linux `uvcvideo` binds it, but capture fails: the bulk endpoint uses 64-byte packets and `sizeimage` stays 0. This module claims streaming interface 1, reads H.264 from bulk endpoint `0x82`, and creates a normal `/dev/videoN` node.

USB `2ca3:0020` is a different mode. It is not a camera. Do not use this driver for it.

## Do not USB-reset the receiver

A USB reset switches the receiver from `0021` to `0020`. Recover it by power-cycling the receiver, not by resetting the USB device.

## Build

Needs kernel headers and a compiler:

```bash
sudo apt install build-essential linux-headers-$(uname -r)
make
make test
```

Load only after you mean to take the camera from `uvcvideo`:

```bash
sudo make install
sudo modprobe dji_sdr_v4l2
```

This kernel has no USB interface `driver_override` file. `make install` adds a udev helper that unbinds `uvcvideo` from streaming interface 1 and binds this driver. If a userspace program already holds the interface, the helper leaves it alone.

If the receiver is already plugged in, unplug and replug it, or bind by hand:

```bash
echo -n <iface> | sudo tee /sys/bus/usb/drivers/uvcvideo/unbind
echo -n <iface> | sudo tee /sys/bus/usb/drivers/dji_sdr_v4l2/bind
```

`<iface>` is the streaming interface, for example `3-2:1.1`.

DKMS:

```bash
sudo cp -a . /usr/src/dji-sdr-v4l2-0.1.0
sudo dkms add -m dji-sdr-v4l2 -v 0.1.0
sudo dkms install -m dji-sdr-v4l2 -v 0.1.0
```

## Capture

Default request is format 1, frame 2, 50 fps. Change the interval with the module parameter `frame_interval` (100 ns units, default `200000`).

```bash
ffmpeg -f v4l2 -input_format h264 -i /dev/video0 -c copy out.h264
ffplay -f v4l2 -input_format h264 -i /dev/video0
```

The node number is whatever the kernel assigns. `v4l2-ctl --list-devices` shows `DJI SDR`.

Stop and start again without a replug. The driver clears the bulk halt only when the stream stops.

## Unload

```bash
sudo modprobe -r dji_sdr_v4l2
```

## Status

The userspace parser test and the disconnect-lifetime source test pass. The module builds against kernel `7.0.0-56-generic`.

USB disconnect keeps `dji_dev` alive until the last V4L2 close. Do not free the device in `dji_disconnect` while userspace still holds `/dev/videoN`.
