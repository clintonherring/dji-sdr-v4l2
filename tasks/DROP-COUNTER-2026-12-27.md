# Drop counter and queue depth (2026-12-27)

Clinton asked to check whether driver jerk on extreme motion is missed frames.

The module now exposes these files on the streaming interface, for example `/sys/bus/usb/devices/6-1:1.1/`:

- `frames` — frames handed to V4L2
- `dropped` — completed frames thrown away because no vb2 buffer was free
- `urb_errors` — bulk completion errors other than shutdown
- `parse_errors` — parser error count
- `queue_buffers` — vb2 buffer count chosen at queue setup
- `queued_now` — buffers currently waiting for a frame
- `min_queued` — lowest free-buffer count seen this stream

USB queue depth stays 32 URBs of 16384 bytes. Stop also logs the same counters.

This is a measurement build. Queue depth is unchanged until the counters are read.

## Crash on FIFO retry

A failed `STREAMON` left buffers on the driver's internal list. vb2 then reclaimed those buffers as queued. The next `STREAMON` queued them into the driver again, `dji_emit_frame` walked a poisoned list, and the Firebat oopsed.

The driver now returns every queued buffer with `VB2_BUF_STATE_QUEUED` when start fails, buffer init starts the list node empty, queue refuses a second add, and every remove uses `list_del_init`.
