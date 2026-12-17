/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include <errno.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <graphics/venus/venus_client.h>
#include <graphics/venus/venus_ring.h>

#ifdef __HAIKU__
#include <Application.h>
#include <Bitmap.h>
#include <MessageRunner.h>
#include <View.h>
#include <Window.h>

static const uint32 kMsgNextFrame = 'vFrm';

class VenusPreviewView : public BView {
public:
	VenusPreviewView(BRect bounds, struct venus_client* client,
		uint32_t ctxId, const struct venus_blob* blob,
		uint32_t width, uint32_t height)
		:
		BView(bounds, "venus_view", B_FOLLOW_ALL, B_WILL_DRAW),
		fClient(client),
		fCtxId(ctxId),
		fBlob(blob),
		fWidth(width),
		fHeight(height),
		fFrameIndex(0),
		fRunner(NULL)
	{
		fBitmap = new BBitmap(BRect(0, 0, width - 1, height - 1), B_RGBA32);
	}

	virtual ~VenusPreviewView()
	{
		delete fRunner;
		delete fBitmap;
	}

	virtual void AttachedToWindow()
	{
		SetViewColor(B_TRANSPARENT_COLOR);
		BMessage msg(kMsgNextFrame);
		fRunner = new BMessageRunner(BMessenger(this), &msg, 16666);
		RenderNextFrame();
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == kMsgNextFrame) {
			RenderNextFrame();
			return;
		}
		BView::MessageReceived(message);
	}

	virtual void Draw(BRect updateRect)
	{
		(void)updateRect;
		if (fBitmap != NULL && fBitmap->IsValid())
			DrawBitmap(fBitmap, Bounds());
	}

private:
	void RenderNextFrame()
	{
		if (fBitmap == NULL || !fBitmap->IsValid())
			return;

		struct venus_rsp_present_blit rsp;
		uint32_t stride = fWidth * 4U;
		int rc = venus_client_present_blit(fClient, fCtxId, 0, fBlob,
			fWidth, fHeight, stride, VENUS_PIXEL_FORMAT_BGRA8888,
			fFrameIndex++, &rsp);
		if (rc == 0) {
			memcpy(fBitmap->Bits(), fBlob->host_ptr,
				(size_t)stride * (size_t)fHeight);
			Invalidate();
		}
	}

	struct venus_client* fClient;
	uint32_t fCtxId;
	const struct venus_blob* fBlob;
	uint32_t fWidth;
	uint32_t fHeight;
	uint32_t fFrameIndex;
	BBitmap* fBitmap;
	BMessageRunner* fRunner;
};

class VenusPreviewWindow : public BWindow {
public:
	VenusPreviewWindow(struct venus_client* client, uint32_t ctxId,
		const struct venus_blob* blob, uint32_t width, uint32_t height,
		const char* title)
		:
		BWindow(BRect(100, 100, 100 + width - 1, 100 + height - 1),
			title, B_TITLED_WINDOW, B_QUIT_ON_WINDOW_CLOSE)
	{
		VenusPreviewView* view = new VenusPreviewView(Bounds(), client,
			ctxId, blob, width, height);
		AddChild(view);
	}
};

class VenusPreviewApp : public BApplication {
public:
	VenusPreviewApp(struct venus_client* client, uint32_t ctxId,
		const struct venus_blob* blob, uint32_t width, uint32_t height,
		const char* title)
		:
		BApplication("application/x-vnd.RenkuOS-VenusPreview")
	{
		VenusPreviewWindow* win = new VenusPreviewWindow(client, ctxId,
			blob, width, height, title);
		win->Show();
	}
};
#endif /* __HAIKU__ */


static int
dump_bgra_ppm(const char *path, const uint8_t *bgra, uint32_t width,
	uint32_t height, uint32_t stride)
{
	FILE *f = fopen(path, "wb");
	if (f == NULL) {
		fprintf(stderr, "venus_preview: failed to open '%s': %s\n",
			path, strerror(errno));
		return -1;
	}
	fprintf(f, "P6\n%u %u\n255\n", width, height);
	uint32_t y, x;
	for (y = 0; y < height; y++) {
		const uint8_t *row = bgra + (size_t)y * stride;
		for (x = 0; x < width; x++) {
			uint8_t rgb[3] = { row[x * 4 + 2], row[x * 4 + 1], row[x * 4 + 0] };
			if (fwrite(rgb, 1, 3, f) != 3) {
				fprintf(stderr, "venus_preview: write failed on '%s'\n", path);
				fclose(f);
				return -1;
			}
		}
	}
	if (fclose(f) != 0) {
		fprintf(stderr, "venus_preview: close failed on '%s'\n", path);
		return -1;
	}
	return 0;
}


static int
run_headless(struct venus_client *client, uint32_t ctx_id,
	const struct venus_blob *blob, uint32_t width, uint32_t height,
	uint32_t frames, const char *dump_ppm_path)
{
	uint32_t stride = width * 4U;
	size_t byte_size = (size_t)stride * (size_t)height;
	uint32_t i;

	for (i = 0; i < frames; i++) {
		struct venus_rsp_present_blit rsp;
		int rc = venus_client_present_blit(client, ctx_id, 0, blob,
			width, height, stride, VENUS_PIXEL_FORMAT_BGRA8888, i, &rsp);
		if (rc < 0) {
			fprintf(stderr, "venus_preview: frame %u failed: %s\n",
				i, venus_strerror(rc));
			return 1;
		}
		uint32_t host_crc = venus_crc32(blob->host_ptr, byte_size);
		if (host_crc != rsp.pixel_crc32) {
			fprintf(stderr,
				"venus_preview: frame %u CRC mismatch (host 0x%08x != guest 0x%08x)\n",
				i, host_crc, rsp.pixel_crc32);
			return 1;
		}
		printf("frame %u: %ux%u %s render=%llu us crc=0x%08x OK\n",
			rsp.frame_index, rsp.width, rsp.height,
			rsp.used_vulkan ? "vulkan" : "sw",
			(unsigned long long)(rsp.render_time_ns / 1000ULL),
			host_crc);
		if (dump_ppm_path != NULL && i + 1 == frames) {
			if (dump_bgra_ppm(dump_ppm_path, (const uint8_t *)blob->host_ptr,
				width, height, stride) != 0)
				return 1;
		}
	}
	return 0;
}


int
main(int argc, char **argv)
{
	const char *socket_path = VENUS_CTRL_DEFAULT_SOCKET;
	const char *dump_ppm = NULL;
	uint32_t width = 320;
	uint32_t height = 240;
	uint32_t frames = 5;
	bool headless = false;

	static const struct option long_opts[] = {
		{ "socket", required_argument, NULL, 'u' },
		{ "width", required_argument, NULL, 'W' },
		{ "height", required_argument, NULL, 'H' },
		{ "frames", required_argument, NULL, 'n' },
		{ "dump-ppm", required_argument, NULL, 'o' },
		{ "headless", no_argument, NULL, 'b' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "u:W:H:n:o:bh", long_opts, NULL)) != -1) {
		switch (opt) {
			case 'u': socket_path = optarg; break;
			case 'W': width = (uint32_t)strtoul(optarg, NULL, 10); break;
			case 'H': height = (uint32_t)strtoul(optarg, NULL, 10); break;
			case 'n': frames = (uint32_t)strtoul(optarg, NULL, 10); break;
			case 'o': dump_ppm = optarg; break;
			case 'b': headless = true; break;
			case 'h':
			default:
				fprintf(stderr,
					"Usage: %s [--socket <path>] [--width W] [--height H] [--headless] [--frames N] [--dump-ppm <file>]\n",
					argv[0]);
				return (opt == 'h') ? 0 : 1;
		}
	}

	if (width == 0 || height == 0 || width > 4096 || height > 4096) {
		fprintf(stderr, "venus_preview: invalid dimensions %ux%u\n", width, height);
		return 1;
	}

	struct venus_client *client = NULL;
	int rc = venus_client_connect(socket_path, "venus_preview", &client);
	if (rc < 0) {
		fprintf(stderr, "venus_preview: connect(%s) failed: %s\n",
			socket_path, venus_strerror(rc));
		return 1;
	}

	const struct venus_rsp_hello *info = venus_client_info(client);
	printf("Connected to Reverse Venus guest: backend='%s' device='%s' "
		"vk=%u.%u.%u features=0x%x\n",
		info->backend_name, info->device_name,
		info->vk_api_version >> 22,
		(info->vk_api_version >> 12) & 0x3FFU,
		info->vk_api_version & 0xFFFU,
		info->server_features);

	uint32_t ctx_id = 0;
	rc = venus_client_ctx_create(client, VENUS_CAPSET_ID_VENUS,
		"venus_preview", &ctx_id);
	if (rc < 0) {
		fprintf(stderr, "venus_preview: ctx_create failed: %s\n",
			venus_strerror(rc));
		venus_client_disconnect(client);
		return 1;
	}

	struct venus_blob fb_blob;
	memset(&fb_blob, 0, sizeof(fb_blob));
	rc = venus_client_blob_create(client, ctx_id, VENUS_BLOB_MEM_GUEST,
		VENUS_BLOB_FLAG_MAPPABLE, 0, (uint64_t)width * height * 4ULL,
		&fb_blob);
	if (rc < 0) {
		fprintf(stderr, "venus_preview: blob_create failed: %s\n",
			venus_strerror(rc));
		venus_client_ctx_destroy(client, ctx_id);
		venus_client_disconnect(client);
		return 1;
	}

	int exit_code = 0;
#ifdef __HAIKU__
	if (!headless) {
		char title[192];
		snprintf(title, sizeof(title), "Reverse Venus (%s)",
			info->device_name);
		VenusPreviewApp app(client, ctx_id, &fb_blob, width, height, title);
		app.Run();
	} else {
		exit_code = run_headless(client, ctx_id, &fb_blob, width, height,
			frames, dump_ppm);
	}
#else
	(void)headless;
	exit_code = run_headless(client, ctx_id, &fb_blob, width, height, frames,
		dump_ppm);
#endif

	venus_client_blob_destroy(client, ctx_id, &fb_blob);
	venus_client_ctx_destroy(client, ctx_id);
	venus_client_disconnect(client);
	return exit_code;
}
