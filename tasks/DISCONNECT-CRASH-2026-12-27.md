# Disconnect crash (2026-12-27)

fieldserver1 oopsed again. Dump: `/var/crash/202612270005`.

## What the dump shows

- USB `6-1` disconnected while the FIFO isolate was running.
- Driver logged `stream stop frames=46053 dropped=0 urb_errors=11`.
- 4 ms later, ffmpeg thread `dmx0:video4linu` issued ioctl `0xc0585611` (`VIDIOC_DQBUF`).
- `v4l2_ioctl` hit a NULL pointer. kdump ran and the host rebooted.

The GOP/smudge capture never reached the host. SSH was already down.

## Cause

`dji_disconnect` unregisters the video node and then `kfree(dev)` while userspace still holds `/dev/video0`. The video device uses `video_device_release_empty`, so nothing keeps `dji_dev` alive until the last close.

## Fix, installed

Keep `dji_dev` until `v4l2_device` refcount hits 0. Disconnect stops URBs, unregisters the node, disconnects the V4L2 parent, and drops the probe ref. `dji_v4l2_release` frees the struct after the last close.

Installed on fieldserver1 as srcversion `BE4D65CBA27897606329ED6`. Parser test and `tests/test_disconnect_lifetime.c` passed. Capture was not started after the reload. `/dev/video0` came back as `DJI SDR`.

## Pause then resume

Clinton paused at 01:10 because the SDR was not picking up the computer. He said keep going at 01:11. No USB reset. No stream after the install.
