// Camera.xapp — Webcam capture app for FreeBSD-X
//
// Features:
//   • Live preview: the camera service reads the camera and sends the pictures through a
//     pipe, also while recording (a sandboxed app opens no device itself)
//   • Device selector (paged CameraOpcode::ListDevices)
//   • Still capture → CameraOpcode::CaptureStill → ~/Pictures/camera_TIMESTAMP.jpg
//   • Video recording → StartRecording / StopRecording → ~/Videos/camera_TIMESTAMP.mp4
//   • Recent captures gallery (the last photos, small)
//   • MIME handler registration for image/x-webcam

#include "xkit/widget.h"
#include "xkit/translator.h"
#include "xkit/application.h"
#include "xkit/video_surface.h"
#include "xkit/media_file.h"
#include "xkit/xbus_client.h"
#include "shared/protocol.h"
#include <memory>
#include <string>
#include <vector>
#include <cstring>
#include <format>
#include <chrono>
#include <thread>
#include <utility>

using namespace fbx::xkit;
using namespace fbx::shared;

static XBusClient* g_xbus = nullptr;
static bool g_recording = false;
// The screen stays on, unlocked, and the computer awake while it records.
static void keepAwake(bool on) {
    if (g_xbus) g_xbus->Call("com.freebsdx.Idle", static_cast<uint32_t>(on ? IdleOpcode::Hold : IdleOpcode::Release), {}, nullptr);
}
static bool g_gone = false;       // its pictures ended while recording: unplugged, say
static bool g_busy = false;       // the camera service is taking a photo, starting or stopping

int main() {
    constexpr uint32_t kPrevW = 640, kPrevH = 480;

    // ── Live Preview ─────────────────────────────────────────────────────────
    auto preview = std::make_shared<XVideoSurface>(kPrevW, kPrevH);
    preview->setFixedSize(kPrevW, kPrevH);

    auto preview_status = std::make_shared<TextWidget>(fbx::xkit::tr("No camera connected"), textSize(TextRole::Body));
    preview_status->setColor(ThemeRole::TextSecondary);

    // ── Device selector ──────────────────────────────────────────────────────
    auto device_label = std::make_shared<TextWidget>(fbx::xkit::tr("Device: —"), textSize(TextRole::Body));
    device_label->setColor(ThemeRole::Text);

    // ── Resolution display ───────────────────────────────────────────────────
    auto res_label = std::make_shared<TextWidget>("640×480", textSize(TextRole::Caption));
    res_label->setColor(ThemeRole::TextSecondary);

    // ── Still capture path label ─────────────────────────────────────────────
    auto capture_path = std::make_shared<TextWidget>("", textSize(TextRole::Caption));
    capture_path->setColor(ThemeRole::Success);

    // ── Recording label ──────────────────────────────────────────────────────
    auto record_label = std::make_shared<TextWidget>("", textSize(TextRole::Caption));
    record_label->setColor(ThemeRole::Danger);

    // ── Recent captures gallery (the last photos) ──────────────────────────
    constexpr size_t kMaxGallery = 2;
    auto gallery_row = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
    // `photo` is the file just saved, open: the sandbox can't open it by its path.
    auto add_to_gallery = [gallery_row](const fbx::xserver::UniqueFd& photo, const std::string& path) {
        static std::vector<std::shared_ptr<Widget>> cards;
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        std::string error;
        if (!photo || !decodeImageFd(photo.get(), path, rgba, w, h, error, 192)) return;
        auto thumb = std::make_shared<ImageWidget>(std::move(rgba), w, h);
        thumb->setFitMode(ImageFitMode::Contain);
        thumb->setFixedSize(96, 72);
        auto card = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{thumb});
        card->setBackgroundColor(ThemeRole::SurfaceRaised);
        card->setPadding(3);
        card->setBorderRadius(radius::control);
        cards.insert(cards.begin(), card);                       // the newest first
        if (cards.size() > kMaxGallery) cards.pop_back();
        gallery_row->clearChildren();
        for (const auto& c : cards) {
            gallery_row->addChild(c);
            gallery_row->addChild(std::make_shared<Spacer>(1, 6));
        }
    };

    // ── Live pictures ────────────────────────────────────────────────────────
    // The cameras there are, and which is shown; none listed: looked for every few seconds.
    auto devices    = std::make_shared<std::vector<CameraDevicePage>>();
    auto device_idx = std::make_shared<int>(0);
    auto look_again = [devices, device_idx]() {
        devices->clear();
        *device_idx = 0;
        XApplication::requestFrame();
    };
    auto show_pictures = [preview, preview_status, look_again](fbx::xserver::UniqueFd pipe) {
        if (!pipe) {
            preview_status->setText(fbx::xkit::tr("No picture: the camera is in use, or switched off in Privacy"));
            return;
        }
        preview_status->setText("");
        (void)preview->openFrames(std::move(pipe), kCameraPreviewWidth, kCameraPreviewHeight,
            [preview_status, look_again]() {
                // (Not when this app closed it: unplugged, say. Plugged in again, it's shown again.)
                XApplication::post([preview_status, look_again]() {
                    preview_status->setText(fbx::xkit::tr("The camera stopped"));
                    if (g_recording || g_busy) g_gone = true; else look_again();
                });
            });
    };
    auto ask_preview = [show_pictures]() {
        if (!g_xbus) return;
        g_xbus->Call("com.freebsdx.Camera", static_cast<uint32_t>(CameraOpcode::Preview), {},
            [show_pictures](const XBusMessage&) { show_pictures(g_xbus->takeIncomingFd()); });
    };

    // open_device: defined as a shared_ptr<function> so button callbacks
    // can capture it before it is fully constructed.
    auto open_device_fn = std::make_shared<std::function<void()>>();

    // ── Capture button ────────────────────────────────────────────────────────
    auto capture_btn_label = std::make_shared<TextWidget>(fbx::xkit::tr("Capture"), textSize(TextRole::Body));
    auto capture_btn = std::make_shared<ButtonWidget>(
        capture_btn_label,
        [capture_path, add_to_gallery, ask_preview, preview]() {
            if (!g_xbus || g_busy) return;
            if (g_recording) { capture_path->setText(fbx::xkit::tr("Stop recording first")); return; }
            g_busy = true;
            capture_path->setColor(ThemeRole::TextSecondary);
            capture_path->setText(fbx::xkit::tr("Taking the photo…"));
            preview->close();               // the camera does one thing at a time
            CameraStillRequest req{};
            g_xbus->Call("com.freebsdx.Camera",
                static_cast<uint32_t>(CameraOpcode::CaptureStill),
                {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                [capture_path, add_to_gallery, ask_preview](const XBusMessage& resp) {
                    g_busy = false;
                    ask_preview();
                    const auto photo = g_xbus->takeIncomingFd();
                    CameraStillResult res{};
                    std::memcpy(&res, resp.payload_, sizeof(res));
                    capture_path->setColor(res.success_ ? ThemeRole::Success : ThemeRole::Danger);
                    if (res.success_) {
                        capture_path->setText(std::string(res.path_));
                        add_to_gallery(photo, std::string(res.path_));
                    } else {
                        capture_path->setText(fbx::xkit::tr("The photo couldn't be taken"));
                    }
                });
        });

    // ── Record button ─────────────────────────────────────────────────────────
    auto record_btn_label = std::make_shared<TextWidget>(fbx::xkit::tr("Record"), textSize(TextRole::Body));
    auto record_btn = std::make_shared<ButtonWidget>(
        record_btn_label,
        [record_btn_label, record_label, show_pictures, ask_preview, look_again, preview]() {
            if (!g_xbus || g_busy) return;
            g_busy = true;
            record_label->setColor(ThemeRole::Danger);
            if (!g_recording) {
                g_gone = false;
                preview->close();
                CameraRecordRequest req{};
                g_xbus->Call("com.freebsdx.Camera",
                    static_cast<uint32_t>(CameraOpcode::StartRecording),
                    {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                    [record_btn_label, record_label, show_pictures, ask_preview](const XBusMessage& resp) {
                        g_busy = false;
                        auto pictures = g_xbus->takeIncomingFd();
                        CameraState st{};
                        std::memcpy(&st, resp.payload_, sizeof(st));
                        if (st.recording_) {
                            g_recording = true;
                            keepAwake(true);
                            record_btn_label->setText(fbx::xkit::tr("Stop"));
                            record_label->setText(fbx::xkit::tr("Recording…"));
                            show_pictures(std::move(pictures));
                        } else {
                            ask_preview();
                            record_label->setText(fbx::xkit::tr("Couldn't start recording"));
                        }
                    });
            } else {
                preview->close();
                g_xbus->Call("com.freebsdx.Camera",
                    static_cast<uint32_t>(CameraOpcode::StopRecording),
                    {},
                    [record_btn_label, record_label, ask_preview, look_again](const XBusMessage& resp) {
                        g_busy = false;
                        CameraRecordResult res{};
                        std::memcpy(&res, resp.payload_, sizeof(res));
                        g_recording = false;
                        keepAwake(false);
                        if (std::exchange(g_gone, false)) look_again(); else ask_preview();
                        record_btn_label->setText(fbx::xkit::tr("Record"));
                        record_label->setColor(res.success_ ? ThemeRole::Success : ThemeRole::Danger);
                        record_label->setText(
                            res.success_ ? std::string(res.path_) : fbx::xkit::tr("The recording wasn't saved"));
                    });
            }
        });

    // ── Prev / next device buttons ────────────────────────────────────────────
    auto prev_dev_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("<", textSize(TextRole::Body)),
        [devices, device_idx, open_device_fn]() {
            if (devices->empty() || g_busy || g_recording) return;   // (the name and the camera stay one)
            *device_idx = (*device_idx + static_cast<int>(devices->size()) - 1)
                          % static_cast<int>(devices->size());
            if (*open_device_fn) (*open_device_fn)();
        });

    auto next_dev_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>(">", textSize(TextRole::Body)),
        [devices, device_idx, open_device_fn]() {
            if (devices->empty() || g_busy || g_recording) return;   // (the name and the camera stay one)
            *device_idx = (*device_idx + 1) % static_cast<int>(devices->size());
            if (*open_device_fn) (*open_device_fn)();
        });

    // ── open_device implementation ────────────────────────────────────────────
    *open_device_fn = [device_label, res_label,
                       devices, device_idx, ask_preview, preview]() {
        if (devices->empty() || g_busy || g_recording) return;
        preview->close();
        int i = *device_idx;
        const auto& dev = (*devices)[static_cast<size_t>(i)];
        std::string path = dev.path_;
        device_label->setText(fbx::xkit::trf("Device: {0}",
            {std::string(dev.name_[0] ? dev.name_ : path.c_str())}));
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

        ask_preview();
    };

    // ── Layout ───────────────────────────────────────────────────────────────
    auto device_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        prev_dev_btn,
        std::make_shared<Spacer>(8, 1),
        device_label,
        std::make_shared<Spacer>(8, 1),
        next_dev_btn,
    });
    device_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    device_label->setFlexGrow(1.0f);       // "<" and ">" at the two ends
    capture_btn->setFixedSize(0, 40);
    record_btn->setFixedSize(0, 40);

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
        std::make_shared<TextWidget>(fbx::xkit::tr("Recent"), textSize(TextRole::Body)),
        std::make_shared<Spacer>(1, 8),
        gallery_row,
    });
    controls->setPadding(18);
    controls->setFixedSize(260, 0);
    controls->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    controls->setBackgroundColor(ThemeRole::Surface);
    controls->setBorderRadius(radius::card);

    auto preview_col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        preview,
        std::make_shared<Spacer>(1, 6),
        preview_status,
    });
    preview_col->setMainAxisAlignment(MainAxisAlignment::Center);
    preview_col->setCrossAxisAlignment(CrossAxisAlignment::Center);
    preview_col->setFlexGrow(1.0f);

    auto main_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        preview_col,
        std::make_shared<Spacer>(20, 1),
        controls,
    });
    main_row->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    main_row->setFlexGrow(1.0f);

    auto root = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        std::make_shared<TextWidget>(fbx::xkit::tr("Camera"), textSize(TextRole::Title)),
        std::make_shared<Spacer>(1, 12),
        main_row,
    });
    root->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    root->setBackgroundColor(ThemeRole::Background);
    root->setPadding(20);

    return XApplication::Run(root, "/tmp/freebsdx.sock", /*sandboxed=*/false,
        /*is_shell=*/false,
        [preview, preview_status, devices, device_idx, open_device_fn,
         device_label, res_label](XBusClient& xbus)
    {
        g_xbus = &xbus;

        XApplication::setTitle(fbx::xkit::tr("Camera"));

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
                        if (page == 0) preview_status->setText(fbx::xkit::tr("No camera detected"));
                        return;
                    }
                    devices->push_back(pg);
                    if (page == 0 && *open_device_fn) (*open_device_fn)();
                    if (pg.has_more_ && page < 31) list_page(page + 1);
                });
        };
        list_page(0);
        // None yet: one that's plugged in now is seen.
        XApplication::setOnFrame([devices, last = std::chrono::steady_clock::now()]() mutable {
            if (!devices->empty()) return;
            constexpr auto kEvery = std::chrono::seconds(3);
            const auto now = std::chrono::steady_clock::now();
            if (now - last >= kEvery) { last = now; list_page(0); }
            XApplication::wakeIn(std::chrono::duration<double, std::milli>(kEvery - (now - last)).count() + 1);
        });
    });
}
