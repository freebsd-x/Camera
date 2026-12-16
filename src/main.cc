// Camera.xapp — Webcam capture app for FreeBSD-X
//
// Features:
//   • Live preview via XVideoSurface opening /dev/video0 (FFmpeg V4L2 input)
//   • Device selector (paged CameraOpcode::ListDevices)
//   • Still capture → CameraOpcode::CaptureStill → ~/Pictures/camera_TIMESTAMP.jpg
//   • Video recording → StartRecording / StopRecording → ~/Videos/camera_TIMESTAMP.mp4
//   • Recent captures gallery (last 5 stills shown as thumbnails)
//   • MIME handler registration for image/x-webcam

#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/video_surface.h"
#include "xkit/xbus_client.h"
#include "shared/protocol.h"
#include <memory>
#include <string>
#include <vector>
#include <cstring>
#include <format>
#include <chrono>
#include <thread>

using namespace fbx::xkit;
using namespace fbx::shared;

static XBusClient* g_xbus = nullptr;
static bool g_recording = false;

int main() {
    constexpr uint32_t kPrevW = 640, kPrevH = 480;

    // ── Live Preview ─────────────────────────────────────────────────────────
    auto preview = std::make_shared<XVideoSurface>(kPrevW, kPrevH);
    preview->setFixedSize(kPrevW, kPrevH);

    auto preview_status = std::make_shared<TextWidget>("No camera connected", 13.0f);
    preview_status->setColor(Color{0.55f, 0.55f, 0.55f, 1.0f});

    // ── Device selector ──────────────────────────────────────────────────────
    auto device_label = std::make_shared<TextWidget>("Device: —", 12.0f);
    device_label->setColor(Color{0.75f, 0.75f, 0.75f, 1.0f});

    // ── Resolution display ───────────────────────────────────────────────────
    auto res_label = std::make_shared<TextWidget>("640×480", 11.0f);
    res_label->setColor(Color{0.5f, 0.5f, 0.5f, 1.0f});

    // ── Still capture path label ─────────────────────────────────────────────
    auto capture_path = std::make_shared<TextWidget>("", 11.0f);
    capture_path->setColor(Color{0.6f, 0.85f, 0.6f, 1.0f});

    // ── Recording label ──────────────────────────────────────────────────────
    auto record_label = std::make_shared<TextWidget>("", 11.0f);
    record_label->setColor(Color{0.9f, 0.4f, 0.4f, 1.0f});

    // ── Recent captures gallery (last 5 thumbnails) ──────────────────────────
    constexpr int kMaxGallery = 5;
    auto gallery_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{});
    auto gallery_paths = std::make_shared<std::vector<std::string>>();

    auto add_to_gallery = [gallery_row, gallery_paths](const std::string& path) {
        gallery_paths->push_back(path);
        if (static_cast<int>(gallery_paths->size()) > kMaxGallery)
            gallery_paths->erase(gallery_paths->begin());
        gallery_row->clearChildren();
        for (const auto& p : *gallery_paths) {
            auto thumb = std::make_shared<ImageWidget>(p);
            thumb->setFixedSize(96, 72);
            auto card = std::make_shared<FlexColumn>(
                std::vector<std::shared_ptr<Widget>>{thumb});
            card->setBackgroundColor(Color{0.15f, 0.15f, 0.2f, 1.0f});
            card->setPadding(3);
            gallery_row->addChild(card);
            gallery_row->addChild(std::make_shared<Spacer>(6, 1));
        }
    };

    // ── Device state (shared by device navigation and open_device) ───────────
    auto devices    = std::make_shared<std::vector<CameraDevicePage>>();
    auto device_idx = std::make_shared<int>(0);

    // open_device: defined as a shared_ptr<function> so button callbacks
    // can capture it before it is fully constructed.
    auto open_device_fn = std::make_shared<std::function<void()>>();

    // ── Capture button ────────────────────────────────────────────────────────
    auto capture_btn_label = std::make_shared<TextWidget>("Capture", 14.0f);
    auto capture_btn = std::make_shared<ButtonWidget>(
        capture_btn_label,
        [capture_path, add_to_gallery]() {
            if (!g_xbus) return;
            CameraStillRequest req{};
            g_xbus->Call("com.freebsdx.Camera",
                static_cast<uint32_t>(CameraOpcode::CaptureStill),
                {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                [capture_path, add_to_gallery](const XBusMessage& resp) {
                    CameraStillResult res{};
                    std::memcpy(&res, resp.payload_, sizeof(res));
                    if (res.success_) {
                        capture_path->setText(std::string(res.path_));
                        add_to_gallery(std::string(res.path_));
                    } else {
                        capture_path->setText("Capture failed");
                    }
                });
        });

    // ── Record button ─────────────────────────────────────────────────────────
    auto record_btn_label = std::make_shared<TextWidget>("Record", 14.0f);
    auto record_btn = std::make_shared<ButtonWidget>(
        record_btn_label,
        [record_btn_label, record_label]() {
            if (!g_xbus) return;
            if (!g_recording) {
                CameraRecordRequest req{};
                g_xbus->Call("com.freebsdx.Camera",
                    static_cast<uint32_t>(CameraOpcode::StartRecording),
                    {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                    [record_btn_label, record_label](const XBusMessage& resp) {
                        CameraState st{};
                        std::memcpy(&st, resp.payload_, sizeof(st));
                        if (st.recording_) {
                            g_recording = true;
                            record_btn_label->setText("Stop");
                            record_label->setText("Recording...");
                        } else {
                            record_label->setText("Couldn't start recording");
                        }
                    });
            } else {
                g_xbus->Call("com.freebsdx.Camera",
                    static_cast<uint32_t>(CameraOpcode::StopRecording),
                    {},
                    [record_btn_label, record_label](const XBusMessage& resp) {
                        CameraRecordResult res{};
                        std::memcpy(&res, resp.payload_, sizeof(res));
                        g_recording = false;
                        record_btn_label->setText("Record");
                        record_label->setText(
                            res.success_ ? std::string(res.path_) : "The recording wasn't saved");
                    });
            }
        });

    // ── Prev / next device buttons ────────────────────────────────────────────
    auto prev_dev_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("<", 12.0f),
        [devices, device_idx, open_device_fn]() {
            if (devices->empty()) return;
            *device_idx = (*device_idx + static_cast<int>(devices->size()) - 1)
                          % static_cast<int>(devices->size());
            if (*open_device_fn) (*open_device_fn)();
        });

    auto next_dev_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>(">", 12.0f),
        [devices, device_idx, open_device_fn]() {
            if (devices->empty()) return;
            *device_idx = (*device_idx + 1) % static_cast<int>(devices->size());
            if (*open_device_fn) (*open_device_fn)();
        });

    // ── open_device implementation ────────────────────────────────────────────
    *open_device_fn = [preview, preview_status, device_label, res_label,
                       devices, device_idx]() {
        if (devices->empty()) return;
        int i = *device_idx;
        const auto& dev = (*devices)[static_cast<size_t>(i)];
        std::string path = dev.path_;
        device_label->setText("Device: " +
            std::string(dev.name_[0] ? dev.name_ : path.c_str()));
        res_label->setText(std::format("{}x{}",
            dev.width_  ? dev.width_  : 640u,
            dev.height_ ? dev.height_ : 480u));

        // Open via CameraService first
        if (g_xbus) {
            CameraOpenRequest req{};
            std::strncpy(req.path_, path.c_str(), sizeof(req.path_) - 1);
            req.width_  = dev.width_  ? dev.width_  : 640;
            req.height_ = dev.height_ ? dev.height_ : 480;
            g_xbus->Call("com.freebsdx.Camera",
                static_cast<uint32_t>(CameraOpcode::Open),
                {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                nullptr);
        }

        // Open for live preview via FFmpeg/V4L2
        if (preview->open(path)) {
            preview->play();
            preview_status->setText("");
        } else {
            preview_status->setText("Preview unavailable — capture still works");
        }
    };

    // ── Layout ───────────────────────────────────────────────────────────────
    auto device_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        prev_dev_btn,
        std::make_shared<Spacer>(8, 1),
        device_label,
        std::make_shared<Spacer>(8, 1),
        next_dev_btn,
    });

    auto controls = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        device_row,
        std::make_shared<Spacer>(1, 6),
        res_label,
        std::make_shared<Spacer>(1, 16),
        capture_btn,
        std::make_shared<Spacer>(1, 4),
        capture_path,
        std::make_shared<Spacer>(1, 16),
        record_btn,
        std::make_shared<Spacer>(1, 4),
        record_label,
        std::make_shared<Spacer>(1, 20),
        std::make_shared<DividerWidget>(0.5f),
        std::make_shared<Spacer>(1, 12),
        std::make_shared<TextWidget>("Recent", 12.0f),
        std::make_shared<Spacer>(1, 8),
        gallery_row,
    });
    controls->setPadding(18);
    controls->setFixedSize(220, kPrevH);
    controls->setBackgroundColor(Color{0.1f, 0.11f, 0.16f, 1.0f});

    auto preview_col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        preview,
        std::make_shared<Spacer>(1, 6),
        preview_status,
    });
    preview_col->setAlignment(Alignment::Center);

    auto main_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        preview_col,
        std::make_shared<Spacer>(1, 1),
        controls,
    });

    auto root = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        std::make_shared<TextWidget>("Camera", 20.0f),
        std::make_shared<Spacer>(1, 12),
        main_row,
    });
    root->setBackgroundColor(Color{0.07f, 0.07f, 0.1f, 1.0f});
    root->setPadding(20);

    return XApplication::Run(root, "/tmp/freebsdx.sock", /*sandboxed=*/false,
        /*is_shell=*/false,
        [preview, preview_status, devices, device_idx, open_device_fn,
         device_label, res_label](XBusClient& xbus)
    {
        g_xbus = &xbus;

        // Register MIME handler for image/x-webcam
        MimeSetDefaultRequest mreg{};
        std::strncpy(mreg.mime_type_, "image/x-webcam", sizeof(mreg.mime_type_) - 1);
        std::strncpy(mreg.app_id_,    "com.freebsdx.camera", sizeof(mreg.app_id_) - 1);
        xbus.Call("com.freebsdx.MIME",
            static_cast<uint32_t>(MimeOpcode::SetDefaultHandler),
            {reinterpret_cast<const uint8_t*>(&mreg), sizeof(mreg)},
            nullptr);

        XApplication::setTitle("Camera");

        // Every camera, one a page; the first one opens at once.
        static std::function<void(uint32_t)> list_page;
        list_page = [devices, open_device_fn, preview_status](uint32_t page) {
            g_xbus->Call("com.freebsdx.Camera",
                static_cast<uint32_t>(CameraOpcode::ListDevices),
                {reinterpret_cast<const uint8_t*>(&page), sizeof(page)},
                [devices, open_device_fn, preview_status, page](const XBusMessage& resp) {
                    CameraDevicePage pg{};
                    std::memcpy(&pg, resp.payload_, sizeof(pg));
                    pg.path_[sizeof(pg.path_) - 1] = pg.name_[sizeof(pg.name_) - 1] = '\0';
                    if (!pg.valid_) {
                        if (page == 0) preview_status->setText("No camera detected");
                        return;
                    }
                    devices->push_back(pg);
                    if (page == 0 && *open_device_fn) (*open_device_fn)();
                    if (pg.has_more_ && page < 31) list_page(page + 1);
                });
        };
        list_page(0);
    });
}
