// Zephyr 3.1.x and newer uses different include scheme
#include <version.h>
#if (KERNEL_VERSION_MAJOR > 3) || ((KERNEL_VERSION_MAJOR == 3) && (KERNEL_VERSION_MINOR >= 1))
#include <zephyr/kernel.h>
#else
#include <zephyr.h>
#endif

// Edge Impulse 相關頭檔（按這個順序最穩定）
#include "edge-impulse-sdk/classifier/ei_run_classifier.h"
#include "edge-impulse-sdk/classifier/ei_print_results.h"
#include "edge-impulse-sdk/classifier/ei_classifier_types.h"
#include "edge-impulse-sdk/porting/ei_classifier_porting.h"
#include "edge-impulse-sdk/dsp/numpy.hpp"

#ifdef EI_NORDIC
#include <nrfx_clock.h>
#endif

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(main, CONFIG_LOG_DEFAULT_LEVEL);

// 模型輸入定義（打包格式，9216 個像素）
#define EI_INPUT_WIDTH    96
#define EI_INPUT_HEIGHT   96
#define EI_INPUT_SIZE     9216   // 96 × 96 = 9216 個像素，每個像素一個 24-bit 值

static uint32_t ei_input_buffer[EI_INPUT_SIZE];  // 每個元素存一個像素的 0xRRGGBB

// Video buffer
#define MAX_FRAME_SIZE  (1024 * 1024)
#define BUFFER_COUNT    4   // 可依 CONFIG_VIDEO_BUFFER_POOL_NUM_MAX 調整

static uint8_t raw_video_data[BUFFER_COUNT][MAX_FRAME_SIZE] __attribute__((section("SDRAM2")));
static struct video_buffer video_buf_metadata[BUFFER_COUNT];

static const struct device *video_dev;
static struct video_format cam_fmt;

// 前處理：RGB565 → 96x96 打包成 9216 個 0xRRGGBB 值
static int prepare_ei_input(const uint8_t *rgb565_buf, uint32_t src_w, uint32_t src_h)
{
    if (src_w != 160 || src_h != 120) {
        LOG_ERR("Camera not 160x120, got %ux%u", src_w, src_h);
        return -1;
    }

    // Center crop: 160×120 → 120×120
    uint32_t crop_w = src_h;                // 120
    uint32_t crop_x = (src_w - crop_w) / 2; // 20

    // 縮放比例：120 → 96
    float scale = (float)EI_INPUT_WIDTH / crop_w;  // ≈ 0.8

    size_t out_idx = 0;

    for (uint32_t dy = 0; dy < EI_INPUT_HEIGHT; dy++) {
        uint32_t src_y = (uint32_t)(dy / scale);   // nearest neighbor

        for (uint32_t dx = 0; dx < EI_INPUT_WIDTH; dx++) {
            uint32_t src_x = (uint32_t)(dx / scale) + crop_x;

            size_t pixel_idx = (src_y * src_w + src_x) * 2;
            uint16_t pixel = (rgb565_buf[pixel_idx] << 8) | rgb565_buf[pixel_idx + 1];

            // RGB565 → RGB888 (0~255)
            uint8_t r = ((pixel >> 11) & 0x1F) * 255 / 31;
            uint8_t g = ((pixel >>  5) & 0x3F) * 255 / 63;
            uint8_t b = ( pixel       & 0x1F) * 255 / 31;

            // 打包成 0xRRGGBB 格式
            uint32_t packed = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;

            ei_input_buffer[out_idx++] = packed;
        }
    }

    // Debug: 印出像網站一樣的 hex 格式
    if (out_idx == EI_INPUT_SIZE) {
        printk("Raw features (packed hex, like EI website) - first 10:\n");
        for (size_t i = 0; i < 10 && i < EI_INPUT_SIZE; i++) {
            printk("0x%06x, ", ei_input_buffer[i]);
        }
        printk("\n");

        printk("Last few packed: 0x%06x 0x%06x 0x%06x 0x%06x 0x%06x\n",
               ei_input_buffer[EI_INPUT_SIZE-5],
               ei_input_buffer[EI_INPUT_SIZE-4],
               ei_input_buffer[EI_INPUT_SIZE-3],
               ei_input_buffer[EI_INPUT_SIZE-2],
               ei_input_buffer[EI_INPUT_SIZE-1]);
    } else {
        LOG_ERR("Output buffer incomplete: %zu / %u", out_idx, EI_INPUT_SIZE);
    }

    return (out_idx == EI_INPUT_SIZE) ? 0 : -1;
}
// signal_t get_data callback
static int ei_get_data(size_t offset, size_t length, float *out_ptr)
{
    if (offset + length > EI_INPUT_SIZE) return -1;

    for (size_t i = 0; i < length; i++) {
        // 直接轉成 float，範圍 0 ~ 16777215 (0xFFFFFF)
        out_ptr[i] = (float) ei_input_buffer[offset + i];
    }

    return 0;
}

static int setup_camera(void)
{
    int ret = video_get_format(video_dev, &cam_fmt);
    if (ret < 0) {
        LOG_ERR("Failed to get format");
        return ret;
    }

    LOG_INF("Video Format: %c%c%c%c %ux%u",
            (char)(cam_fmt.pixelformat), (char)(cam_fmt.pixelformat >> 8),
            (char)(cam_fmt.pixelformat >> 16), (char)(cam_fmt.pixelformat >> 24),
            cam_fmt.width, cam_fmt.height);

    if (cam_fmt.pixelformat != VIDEO_PIX_FMT_RGB565) {
        LOG_ERR("Only RGB565 supported");
        return -EINVAL;
    }

    if (cam_fmt.size > MAX_FRAME_SIZE) {
        LOG_ERR("Frame too big");
        return -ENOMEM;
    }

    for (int i = 0; i < BUFFER_COUNT; i++) {
        struct video_buffer *vb = &video_buf_metadata[i];
        vb->buffer = raw_video_data[i];
        vb->size = cam_fmt.size;
        vb->bytesused = 0;
        vb->type = VIDEO_BUF_TYPE_OUTPUT;

        ret = video_enqueue(video_dev, vb);
        if (ret < 0) {
            LOG_ERR("Enqueue failed %d", i);
            return ret;
        }
    }

    return 0;
}

int main(void)
{
    video_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));
    if (!device_is_ready(video_dev)) {
        LOG_ERR("Camera not ready");
        return 0;
    }

    if (setup_camera() < 0) return 0;

    if (video_stream_start(video_dev, VIDEO_BUF_TYPE_OUTPUT) < 0) {
        LOG_ERR("Stream start failed");
        return 0;
    }

    LOG_INF("Camera streaming. EI FOMO model: 96x96 RGB, 1 class (bluebottle), 12x12 grid");

    uint32_t frame_count = 0;

    while (1) {
        struct video_buffer *vbuf;
        int ret = video_dequeue(video_dev, &vbuf, K_MSEC(500));  // 超時 0.5 秒
        if (ret < 0) continue;

        frame_count++;

        // 每 4 張 frame 推論一次（約 1–3 秒一次，依 FPS）
        if (frame_count % 4 == 0) {
            if (prepare_ei_input(vbuf->buffer, cam_fmt.width, cam_fmt.height) == 0) {
                signal_t signal;
                signal.total_length = EI_INPUT_SIZE;
                signal.get_data     = ei_get_data;

                ei_impulse_result_t result = {0};

                EI_IMPULSE_ERROR res = run_classifier(&signal, &result, false);

                printk("\n--- Inference #%u ---\n", frame_count / 4);
                printk("run_classifier = %d\n", res);

                if (res == EI_IMPULSE_OK) {
                    // 印標準結果（會顯示信心度最高的類別等）
                    ei_print_results(&ei_default_impulse, &result);

                    // FOMO 專屬：列出所有偵測到的物件（信心度 > 0.3）
                    printk("Detected objects (threshold 0.3):\n");
                    for (size_t i = 0; i < result.bounding_boxes_count; i++) {
                        ei_impulse_result_bounding_box_t bb = result.bounding_boxes[i];

                        if (bb.value >= 0.f) {
                            printk("  [%zu] %s : %.3f   grid[x=%3u y=%3u w=%3u h=%3u]\n",
                                   i, bb.label ? bb.label : "?", bb.value,
                                   bb.x, bb.y, bb.width, bb.height);
                        }
                    }

                    if (result.bounding_boxes_count == 0 || result.bounding_boxes[0].value < 0.3f) {
                        printk("  No reliable detections.\n");
                    }
                } else {
                    printk("Inference failed: %d\n", res);
                }
                printk("--------------------\n");
            }
        }

        // 放回 buffer queue
        video_enqueue(video_dev, vbuf);

        // 可選：k_msleep(100); 限制最高 FPS
    }

    return 0;
}