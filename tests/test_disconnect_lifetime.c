/* Userspace check that disconnect does not free the V4L2 device while a
 * file handle can still ioctl it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_file(const char *path)
{
	FILE *fp;
	char *buf;
	long n;

	fp = fopen(path, "rb");
	if (!fp)
		return NULL;
	if (fseek(fp, 0, SEEK_END) || (n = ftell(fp)) < 0) {
		fclose(fp);
		return NULL;
	}
	rewind(fp);
	buf = malloc((size_t)n + 1);
	if (!buf) {
		fclose(fp);
		return NULL;
	}
	if (fread(buf, 1, (size_t)n, fp) != (size_t)n) {
		free(buf);
		fclose(fp);
		return NULL;
	}
	buf[n] = '\0';
	fclose(fp);
	return buf;
}

static const char *func_body(const char *src, const char *sig)
{
	const char *p = strstr(src, sig);

	if (!p)
		return NULL;
	p = strchr(p, '{');
	return p;
}

static int body_has(const char *body, const char *needle)
{
	const char *end;
	int depth = 0;
	const char *p;

	if (!body)
		return 0;
	for (p = body; *p; p++) {
		if (*p == '{')
			depth++;
		else if (*p == '}') {
			depth--;
			if (depth == 0) {
				end = p;
				return strstr(body, needle) && strstr(body, needle) < end;
			}
		}
	}
	return 0;
}

static int fail(const char *msg)
{
	fprintf(stderr, "FAIL %s\n", msg);
	return 1;
}

int main(void)
{
	char *src = read_file("src/dji_sdr_v4l2.c");
	const char *disconnect;
	const char *release;

	if (!src)
		return fail("cannot read src/dji_sdr_v4l2.c");

	disconnect = func_body(src, "static void dji_disconnect(");
	release = func_body(src, "static void dji_v4l2_release(");
	if (!disconnect)
		return fail("dji_disconnect missing");
	if (body_has(disconnect, "kfree(dev)"))
		return fail("dji_disconnect still frees dji_dev");
	if (!body_has(disconnect, "v4l2_device_put("))
		return fail("dji_disconnect must drop the v4l2_device probe ref");
	if (!body_has(disconnect, "v4l2_device_disconnect("))
		return fail("dji_disconnect must mark the V4L2 parent gone");
	if (!release)
		return fail("dji_v4l2_release missing");
	if (!body_has(release, "kfree(dev)"))
		return fail("dji_v4l2_release must free dji_dev");
	if (!strstr(src, "dev->v4l2_dev.release = dji_v4l2_release"))
		return fail("probe must set v4l2_dev.release");

	free(src);
	puts("PASS disconnect lifetime");
	return 0;
}
