# FIFO isolate (2026-12-27)

Clinton watched the kernel driver through a FIFO after the list-bug fix.

Path: `/dev/video0` copy to `/tmp/dji.h264`, then ffmpeg `-use_wallclock_as_timestamps 1 -f h264`, VAAPI constrained baseline, publish to MediaMTX `program`. Throwaway container `dji-v4l2-live`. Stock encoder stayed stopped.

Result: about 50 fps, `dropped=0`, `urb_errors=0`, `parse_errors=0`, queue 32, `min_queued` 28. Clinton said the picture was excellent.

Direct ffmpeg V4L2 read of the same driver had looked jerky on fast motion. Capture counters were already zero then, so the remaining jerk was in V4L2 ingest pacing, not missed frames.

Clinton confirmed the switch. opensar-offline `encode.sh` now copies the `DJI SDR` node into the FIFO. The encoder image still needs a rebuild.
