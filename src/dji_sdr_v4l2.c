// SPDX-License-Identifier: GPL-2.0
/*
 * V4L2 driver for the DJI SDR receiver in camera mode (USB 2ca3:0021).
 *
 * Linux uvcvideo binds this device, but capture fails: the bulk endpoint
 * advertises a 64-byte max packet and sizeimage stays 0. This driver claims
 * streaming interface 1, accepts that packet size, queues bulk URBs, and
 * exposes the H.264 stream as /dev/videoN.
 *
 * Never USB-reset the receiver. A reset switches it to 2ca3:0020, which is
 * not a camera.
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/spinlock.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#include "dji_sdr_parse.h"

#define DJI_VID 0x2ca3
#define DJI_PID_CAMERA 0x0021
#define DJI_STREAM_IFACE 1
#define DJI_EP_IN 0x82
#define DJI_CTRL_LEN 26
#define DJI_VS_PROBE 0x01
#define DJI_VS_COMMIT 0x02
#define DJI_GET_CUR 0x81
#define DJI_SET_CUR 0x01
#define DJI_NUM_URBS 32
#define DJI_URB_SIZE 16384
#define DJI_DEFAULT_INTERVAL 200000
#define DJI_DEFAULT_WIDTH 1920
#define DJI_DEFAULT_HEIGHT 1080

static unsigned int frame_interval = DJI_DEFAULT_INTERVAL;
module_param(frame_interval, uint, 0644);
MODULE_PARM_DESC(frame_interval, "UVC frame interval in 100 ns units (default 200000 = 50 fps)");

struct dji_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct dji_dev {
	struct usb_device *udev;
	struct usb_interface *intf;
	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct vb2_queue queue;
	struct mutex lock;
	spinlock_t qlock;
	spinlock_t parser_lock;
	struct list_head buf_list;
	struct dji_sdr_parser parser;
	struct urb *urbs[DJI_NUM_URBS];
	u8 *urb_bufs[DJI_NUM_URBS];
	u32 sequence;
	u32 frame_size;
	u32 queue_buffers;
	u32 queued_now;
	u32 min_queued;
	atomic_t frames;
	atomic_t dropped;
	atomic_t urb_errors;
	int streaming;
	int disconnected;
	int queue_ready;
	int vdev_registered;
};

static ssize_t dji_stat_show(struct device *dev, struct device_attribute *attr,
			     char *buf, atomic_t *value)
{
	return sysfs_emit(buf, "%u\n", atomic_read(value));
}

static ssize_t frames_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct dji_dev *dji = usb_get_intfdata(to_usb_interface(dev));

	return dji ? dji_stat_show(dev, attr, buf, &dji->frames) : -ENODEV;
}

static ssize_t dropped_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct dji_dev *dji = usb_get_intfdata(to_usb_interface(dev));

	return dji ? dji_stat_show(dev, attr, buf, &dji->dropped) : -ENODEV;
}

static ssize_t urb_errors_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct dji_dev *dji = usb_get_intfdata(to_usb_interface(dev));

	return dji ? dji_stat_show(dev, attr, buf, &dji->urb_errors) : -ENODEV;
}

static ssize_t queue_buffers_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct dji_dev *dji = usb_get_intfdata(to_usb_interface(dev));

	return dji ? sysfs_emit(buf, "%u\n", dji->queue_buffers) : -ENODEV;
}

static ssize_t queued_now_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct dji_dev *dji = usb_get_intfdata(to_usb_interface(dev));

	return dji ? sysfs_emit(buf, "%u\n", dji->queued_now) : -ENODEV;
}

static ssize_t min_queued_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct dji_dev *dji = usb_get_intfdata(to_usb_interface(dev));

	return dji ? sysfs_emit(buf, "%u\n", dji->min_queued) : -ENODEV;
}

static ssize_t parse_errors_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct dji_dev *dji = usb_get_intfdata(to_usb_interface(dev));

	return dji ? sysfs_emit(buf, "%u\n", dji->parser.errors) : -ENODEV;
}

static DEVICE_ATTR_RO(frames);
static DEVICE_ATTR_RO(dropped);
static DEVICE_ATTR_RO(urb_errors);
static DEVICE_ATTR_RO(queue_buffers);
static DEVICE_ATTR_RO(queued_now);
static DEVICE_ATTR_RO(min_queued);
static DEVICE_ATTR_RO(parse_errors);

static struct attribute *dji_stat_attrs[] = {
	&dev_attr_frames.attr,
	&dev_attr_dropped.attr,
	&dev_attr_urb_errors.attr,
	&dev_attr_queue_buffers.attr,
	&dev_attr_queued_now.attr,
	&dev_attr_min_queued.attr,
	&dev_attr_parse_errors.attr,
	NULL,
};

static const struct attribute_group dji_stat_group = {
	.attrs = dji_stat_attrs,
};

static struct dji_buffer *dji_next_buffer(struct dji_dev *dev)
{
	struct dji_buffer *buf = NULL;
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	if (!list_empty(&dev->buf_list)) {
		buf = list_first_entry(&dev->buf_list, struct dji_buffer, list);
		list_del_init(&buf->list);
		if (dev->queued_now)
			dev->queued_now--;
		if (dev->queued_now < dev->min_queued)
			dev->min_queued = dev->queued_now;
	}
	spin_unlock_irqrestore(&dev->qlock, flags);
	return buf;
}

static void dji_emit_frame(void *ctx, const uint8_t *data, size_t len)
{
	struct dji_dev *dev = ctx;
	struct dji_buffer *buf;
	void *dst;
	size_t copy;

	if (!dev->streaming || dev->disconnected)
		return;

	buf = dji_next_buffer(dev);
	if (!buf) {
		atomic_inc(&dev->dropped);
		return;
	}
	atomic_inc(&dev->frames);

	dst = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);
	copy = len;
	if (copy > vb2_plane_size(&buf->vb.vb2_buf, 0))
		copy = vb2_plane_size(&buf->vb.vb2_buf, 0);
	if (dst && copy)
		memcpy(dst, data, copy);
	buf->vb.vb2_buf.timestamp = ktime_get_ns();
	buf->vb.sequence = dev->sequence++;
	buf->vb.field = V4L2_FIELD_NONE;
	vb2_set_plane_payload(&buf->vb.vb2_buf, 0, copy);
	vb2_buffer_done(&buf->vb.vb2_buf,
			copy == len ? VB2_BUF_STATE_DONE : VB2_BUF_STATE_ERROR);
}

static void dji_urb_complete(struct urb *urb)
{
	struct dji_dev *dev = urb->context;
	int rc;

	if (!dev->streaming || dev->disconnected)
		return;

	switch (urb->status) {
	case 0:
		if (urb->actual_length > 0) {
			spin_lock(&dev->parser_lock);
			dji_sdr_parser_push(&dev->parser, urb->transfer_buffer,
					    urb->actual_length, dji_emit_frame, dev);
			spin_unlock(&dev->parser_lock);
		}
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
		return;
	default:
		atomic_inc(&dev->urb_errors);
		break;
	}

	rc = usb_submit_urb(urb, GFP_ATOMIC);
	if (rc && rc != -ENODEV && dev->intf)
		dev_err_ratelimited(&dev->intf->dev, "urb resubmit failed: %d\n", rc);
}

static int dji_uvc_get(struct dji_dev *dev, u8 request, u8 selector, u8 *buf)
{
	int rc;

	rc = usb_control_msg(dev->udev, usb_rcvctrlpipe(dev->udev, 0), request,
			     USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
			     (u16)selector << 8, DJI_STREAM_IFACE, buf, DJI_CTRL_LEN,
			     1000);
	return rc == DJI_CTRL_LEN ? 0 : -EIO;
}

static int dji_uvc_set(struct dji_dev *dev, u8 selector, u8 *buf)
{
	int rc;

	rc = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0), DJI_SET_CUR,
			     USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
			     (u16)selector << 8, DJI_STREAM_IFACE, buf, DJI_CTRL_LEN,
			     1000);
	return rc == DJI_CTRL_LEN ? 0 : -EIO;
}

static int dji_negotiate(struct dji_dev *dev)
{
	u8 *probe;
	u8 *negotiated;
	u32 interval = frame_interval ? frame_interval : DJI_DEFAULT_INTERVAL;
	u32 max_frame;
	int rc = -EIO;

	/* usb_control_msg needs a DMA-capable buffer, not a stack array. */
	probe = kmalloc(DJI_CTRL_LEN, GFP_KERNEL);
	negotiated = kmalloc(DJI_CTRL_LEN, GFP_KERNEL);
	if (!probe || !negotiated) {
		rc = -ENOMEM;
		goto out;
	}
	if (dji_uvc_get(dev, DJI_GET_CUR, DJI_VS_PROBE, probe))
		goto out;
	probe[2] = 1;
	probe[3] = 2;
	probe[4] = interval & 0xff;
	probe[5] = (interval >> 8) & 0xff;
	probe[6] = (interval >> 16) & 0xff;
	probe[7] = (interval >> 24) & 0xff;
	if (dji_uvc_set(dev, DJI_VS_PROBE, probe))
		goto out;
	if (dji_uvc_get(dev, DJI_GET_CUR, DJI_VS_PROBE, negotiated))
		goto out;
	if (dji_uvc_set(dev, DJI_VS_COMMIT, negotiated))
		goto out;

	max_frame = negotiated[18] | (negotiated[19] << 8) |
		    (negotiated[20] << 16) | ((u32)negotiated[21] << 24);
	if (max_frame == 0 || max_frame > DJI_SDR_MAX_FRAME)
		max_frame = DJI_DEFAULT_WIDTH * DJI_DEFAULT_HEIGHT * 2;
	dev->frame_size = max_frame;
	rc = 0;
out:
	kfree(probe);
	kfree(negotiated);
	return rc;
}

static void dji_free_urbs(struct dji_dev *dev)
{
	int i;

	for (i = 0; i < DJI_NUM_URBS; i++) {
		usb_free_urb(dev->urbs[i]);
		dev->urbs[i] = NULL;
		kfree(dev->urb_bufs[i]);
		dev->urb_bufs[i] = NULL;
	}
}

static void dji_stop_urbs(struct dji_dev *dev)
{
	int i;

	dev->streaming = 0;
	for (i = 0; i < DJI_NUM_URBS; i++) {
		if (dev->urbs[i])
			usb_kill_urb(dev->urbs[i]);
	}
	/* Tell the receiver the bulk stream stopped. Do this only at stop. */
	if (!dev->disconnected)
		usb_clear_halt(dev->udev, usb_rcvbulkpipe(dev->udev, DJI_EP_IN));
}

static int dji_start_urbs(struct dji_dev *dev)
{
	int i;
	int rc;
	unsigned long flags;

	spin_lock_irqsave(&dev->parser_lock, flags);
	dji_sdr_parser_reset(&dev->parser);
	spin_unlock_irqrestore(&dev->parser_lock, flags);
	dev->sequence = 0;
	dev->min_queued = dev->queued_now;
	atomic_set(&dev->frames, 0);
	atomic_set(&dev->dropped, 0);
	atomic_set(&dev->urb_errors, 0);
	dev->streaming = 1;
	for (i = 0; i < DJI_NUM_URBS; i++) {
		rc = usb_submit_urb(dev->urbs[i], GFP_KERNEL);
		if (rc) {
			dji_stop_urbs(dev);
			return rc;
		}
	}
	return 0;
}

static int dji_queue_setup(struct vb2_queue *q, unsigned int *nbuffers,
			   unsigned int *nplanes, unsigned int sizes[],
			   struct device *alloc_devs[])
{
	struct dji_dev *dev = vb2_get_drv_priv(q);
	unsigned int size = dev->frame_size ? dev->frame_size :
			    DJI_DEFAULT_WIDTH * DJI_DEFAULT_HEIGHT * 2;

	if (*nplanes)
		return sizes[0] < size ? -EINVAL : 0;
	*nplanes = 1;
	sizes[0] = size;
	if (*nbuffers < 4)
		*nbuffers = 4;
	dev->queue_buffers = *nbuffers;
	return 0;
}

static int dji_buf_init(struct vb2_buffer *vb)
{
	struct dji_buffer *buf = container_of(to_vb2_v4l2_buffer(vb), struct dji_buffer, vb);

	INIT_LIST_HEAD(&buf->list);
	return 0;
}

static void dji_buf_cleanup(struct vb2_buffer *vb)
{
	struct dji_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct dji_buffer *buf = container_of(to_vb2_v4l2_buffer(vb), struct dji_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	if (!list_empty(&buf->list)) {
		list_del_init(&buf->list);
		if (dev->queued_now)
			dev->queued_now--;
	}
	spin_unlock_irqrestore(&dev->qlock, flags);
}

static int dji_buf_prepare(struct vb2_buffer *vb)
{
	struct dji_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
	unsigned int size = dev->frame_size ? dev->frame_size :
			    DJI_DEFAULT_WIDTH * DJI_DEFAULT_HEIGHT * 2;

	if (vb2_plane_size(vb, 0) < size)
		return -EINVAL;
	return 0;
}

static void dji_buf_queue(struct vb2_buffer *vb)
{
	struct dji_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct dji_buffer *buf = container_of(to_vb2_v4l2_buffer(vb), struct dji_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	/* A failed STREAMON can queue the same buffer again. Adding it twice
	 * smashed the list and crashed the host in dji_emit_frame.
	 */
	if (list_empty(&buf->list)) {
		list_add_tail(&buf->list, &dev->buf_list);
		dev->queued_now++;
	}
	spin_unlock_irqrestore(&dev->qlock, flags);
}

static void dji_return_all_buffers(struct dji_dev *dev,
				  enum vb2_buffer_state state)
{
	struct dji_buffer *buf;
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	while (!list_empty(&dev->buf_list)) {
		buf = list_first_entry(&dev->buf_list, struct dji_buffer, list);
		list_del_init(&buf->list);
		if (dev->queued_now)
			dev->queued_now--;
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	dev->queued_now = 0;
	spin_unlock_irqrestore(&dev->qlock, flags);
}

static int dji_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct dji_dev *dev = vb2_get_drv_priv(q);
	int rc;

	if (dev->disconnected)
		rc = -ENODEV;
	else {
		rc = dji_negotiate(dev);
		if (!rc)
			rc = dji_start_urbs(dev);
	}
	if (rc) {
		/* vb2 reclaims these as QUEUED. Leaving them on buf_list made
		 * the next STREAMON queue the same buffers twice and crash.
		 */
		dji_return_all_buffers(dev, VB2_BUF_STATE_QUEUED);
		return rc;
	}
	return 0;
}

static void dji_stop_streaming(struct vb2_queue *q)
{
	struct dji_dev *dev = vb2_get_drv_priv(q);

	dji_stop_urbs(dev);
	dji_return_all_buffers(dev, VB2_BUF_STATE_ERROR);
	v4l2_info(&dev->v4l2_dev,
		  "stream stop frames=%u dropped=%u urb_errors=%u parse_errors=%u queue=%u min_queued=%u urbs=%u\n",
		  atomic_read(&dev->frames), atomic_read(&dev->dropped),
		  atomic_read(&dev->urb_errors), dev->parser.errors,
		  dev->queue_buffers, dev->min_queued, DJI_NUM_URBS);
}

static const struct vb2_ops dji_vb2_ops = {
	.queue_setup = dji_queue_setup,
	.buf_init = dji_buf_init,
	.buf_cleanup = dji_buf_cleanup,
	.buf_prepare = dji_buf_prepare,
	.buf_queue = dji_buf_queue,
	.start_streaming = dji_start_streaming,
	.stop_streaming = dji_stop_streaming,
};

static int dji_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, "dji_sdr_v4l2", sizeof(cap->driver));
	strscpy(cap->card, "DJI SDR", sizeof(cap->card));
	strscpy(cap->bus_info, "usb", sizeof(cap->bus_info));
	return 0;
}

static int dji_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_H264;
	return 0;
}

static int dji_enum_input(struct file *file, void *priv, struct v4l2_input *inp)
{
	if (inp->index)
		return -EINVAL;
	strscpy(inp->name, "DJI SDR", sizeof(inp->name));
	inp->type = V4L2_INPUT_TYPE_CAMERA;
	return 0;
}

static int dji_g_input(struct file *file, void *priv, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int dji_s_input(struct file *file, void *priv, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static int dji_g_parm(struct file *file, void *priv, struct v4l2_streamparm *parm)
{
	u32 interval = frame_interval ? frame_interval : DJI_DEFAULT_INTERVAL;

	if (parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	parm->parm.capture.timeperframe.numerator = interval;
	parm->parm.capture.timeperframe.denominator = 10000000;
	return 0;
}

static int dji_s_parm(struct file *file, void *priv, struct v4l2_streamparm *parm)
{
	return dji_g_parm(file, priv, parm);
}

static void dji_fill_fmt(struct dji_dev *dev, struct v4l2_format *f)
{
	f->fmt.pix.width = DJI_DEFAULT_WIDTH;
	f->fmt.pix.height = DJI_DEFAULT_HEIGHT;
	f->fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = 0;
	f->fmt.pix.sizeimage = dev->frame_size ? dev->frame_size :
			       DJI_DEFAULT_WIDTH * DJI_DEFAULT_HEIGHT * 2;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_REC709;
}

static int dji_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	dji_fill_fmt(video_drvdata(file), f);
	return 0;
}

static int dji_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	dji_fill_fmt(video_drvdata(file), f);
	return 0;
}

static int dji_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct dji_dev *dev = video_drvdata(file);

	if (vb2_is_busy(&dev->queue))
		return -EBUSY;
	dji_fill_fmt(dev, f);
	return 0;
}

static const struct v4l2_ioctl_ops dji_ioctl_ops = {
	.vidioc_querycap = dji_querycap,
	.vidioc_enum_fmt_vid_cap = dji_enum_fmt,
	.vidioc_enum_input = dji_enum_input,
	.vidioc_g_input = dji_g_input,
	.vidioc_s_input = dji_s_input,
	.vidioc_g_fmt_vid_cap = dji_g_fmt,
	.vidioc_try_fmt_vid_cap = dji_try_fmt,
	.vidioc_s_fmt_vid_cap = dji_s_fmt,
	.vidioc_g_parm = dji_g_parm,
	.vidioc_s_parm = dji_s_parm,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations dji_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* Last V4L2 close after USB disconnect. ffmpeg can still ioctl until then. */
static void dji_v4l2_release(struct v4l2_device *v4l2_dev)
{
	struct dji_dev *dev = container_of(v4l2_dev, struct dji_dev, v4l2_dev);

	dji_free_urbs(dev);
	/* A registered node already released the queue in
	 * vb2_video_unregister_device() or vb2_fop_release().
	 */
	if (dev->queue_ready && !dev->vdev_registered)
		vb2_queue_release(&dev->queue);
	v4l2_device_unregister(&dev->v4l2_dev);
	dji_sdr_parser_free(&dev->parser);
	mutex_destroy(&dev->lock);
	kfree(dev);
}

static int dji_alloc_urbs(struct dji_dev *dev)
{
	int i;

	for (i = 0; i < DJI_NUM_URBS; i++) {
		dev->urbs[i] = usb_alloc_urb(0, GFP_KERNEL);
		dev->urb_bufs[i] = kmalloc(DJI_URB_SIZE, GFP_KERNEL);
		if (!dev->urbs[i] || !dev->urb_bufs[i]) {
			dji_free_urbs(dev);
			return -ENOMEM;
		}
		usb_fill_bulk_urb(dev->urbs[i], dev->udev,
				  usb_rcvbulkpipe(dev->udev, DJI_EP_IN),
				  dev->urb_bufs[i], DJI_URB_SIZE, dji_urb_complete, dev);
	}
	return 0;
}

static int dji_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_endpoint_descriptor *ep;
	struct dji_dev *dev;
	int rc;

	if (intf->cur_altsetting->desc.bInterfaceNumber != DJI_STREAM_IFACE)
		return -ENODEV;
	if (usb_find_common_endpoints(intf->cur_altsetting, &ep, NULL, NULL, NULL))
		return -ENODEV;
	if (ep->bEndpointAddress != DJI_EP_IN)
		return -ENODEV;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->udev = udev;
	dev->intf = intf;
	dev->frame_size = DJI_DEFAULT_WIDTH * DJI_DEFAULT_HEIGHT * 2;
	atomic_set(&dev->frames, 0);
	atomic_set(&dev->dropped, 0);
	atomic_set(&dev->urb_errors, 0);
	mutex_init(&dev->lock);
	spin_lock_init(&dev->qlock);
	spin_lock_init(&dev->parser_lock);
	INIT_LIST_HEAD(&dev->buf_list);
	dji_sdr_parser_init(&dev->parser);

	rc = v4l2_device_register(&intf->dev, &dev->v4l2_dev);
	if (rc)
		goto err_free;
	dev->v4l2_dev.release = dji_v4l2_release;

	dev->queue.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dev->queue.io_modes = VB2_MMAP | VB2_READ;
	dev->queue.drv_priv = dev;
	dev->queue.buf_struct_size = sizeof(struct dji_buffer);
	dev->queue.ops = &dji_vb2_ops;
	dev->queue.mem_ops = &vb2_vmalloc_memops;
	dev->queue.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	dev->queue.lock = &dev->lock;
	dev->queue.dev = &intf->dev;
	rc = vb2_queue_init(&dev->queue);
	if (rc)
		goto err_put;
	dev->queue_ready = 1;

	strscpy(dev->vdev.name, "DJI SDR", sizeof(dev->vdev.name));
	dev->vdev.v4l2_dev = &dev->v4l2_dev;
	dev->vdev.fops = &dji_fops;
	dev->vdev.ioctl_ops = &dji_ioctl_ops;
	dev->vdev.release = video_device_release_empty;
	dev->vdev.lock = &dev->lock;
	dev->vdev.queue = &dev->queue;
	dev->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
	video_set_drvdata(&dev->vdev, dev);

	rc = dji_alloc_urbs(dev);
	if (rc)
		goto err_put;

	rc = video_register_device(&dev->vdev, VFL_TYPE_VIDEO, -1);
	if (rc)
		goto err_put;
	dev->vdev_registered = 1;

	usb_set_intfdata(intf, dev);
	rc = sysfs_create_group(&intf->dev.kobj, &dji_stat_group);
	if (rc) {
		usb_set_intfdata(intf, NULL);
		vb2_video_unregister_device(&dev->vdev);
		goto err_put;
	}
	dev_info(&intf->dev, "DJI SDR camera ready as /dev/video%d\n", dev->vdev.num);
	return 0;

err_put:
	/* Drop the probe ref. The video node, if registered, still holds a ref
	 * until vb2_video_unregister_device releases it. dji_v4l2_release frees.
	 */
	v4l2_device_put(&dev->v4l2_dev);
	return rc;
err_free:
	dji_sdr_parser_free(&dev->parser);
	kfree(dev);
	return rc;
}

static void dji_disconnect(struct usb_interface *intf)
{
	struct dji_dev *dev = usb_get_intfdata(intf);

	if (!dev)
		return;
	dev->disconnected = 1;
	sysfs_remove_group(&intf->dev.kobj, &dji_stat_group);
	usb_set_intfdata(intf, NULL);
	/* Stops streaming and wakes DQBUF. The video_device stays alive while
	 * userspace still holds the fd, so this must not free dji_dev.
	 */
	vb2_video_unregister_device(&dev->vdev);
	dji_stop_urbs(dev);
	dji_free_urbs(dev);
	dev->udev = NULL;
	dev->intf = NULL;
	v4l2_device_disconnect(&dev->v4l2_dev);
	v4l2_device_put(&dev->v4l2_dev);
}

static const struct usb_device_id dji_ids[] = {
	{ USB_DEVICE_INTERFACE_NUMBER(DJI_VID, DJI_PID_CAMERA, DJI_STREAM_IFACE) },
	{ }
};
MODULE_DEVICE_TABLE(usb, dji_ids);

static struct usb_driver dji_driver = {
	.name = "dji_sdr_v4l2",
	.id_table = dji_ids,
	.probe = dji_probe,
	.disconnect = dji_disconnect,
};

module_usb_driver(dji_driver);

MODULE_AUTHOR("OpenSAR");
MODULE_DESCRIPTION("V4L2 driver for the DJI SDR receiver camera mode");
MODULE_LICENSE("GPL");
