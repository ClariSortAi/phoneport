#include "frame_server.h"
#include <windows.h>
#include <sddl.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}
#include "log.h"

namespace {
constexpr uint64_t kMaxAgeMs = 1000;
struct FrameOwner {
    AVFrame* value = nullptr;
    ~FrameOwner() { av_frame_free(&value); }
};

// Match the renderer's BT.709 conversion. Export visible pixels, without
// decoder padding, scaling, window chrome or letterboxing. `output` becomes
// width*height*3 bytes, top row first.
bool ToRgb(const AVFrame* source, std::vector<uint8_t>& output, int& width, int& height) {
    FrameOwner downloaded;
    const AVFrame* f = source;
    if (source->format == AV_PIX_FMT_D3D11) {
        downloaded.value = av_frame_alloc();
        if (!downloaded.value || av_hwframe_transfer_data(downloaded.value, source, 0) < 0) return false;
        av_frame_copy_props(downloaded.value, source);
        f = downloaded.value;
    }
    const bool nv12 = f->format == AV_PIX_FMT_NV12;
    const bool p010 = f->format == AV_PIX_FMT_P010LE;
    const bool planar10 = f->format == AV_PIX_FMT_YUV420P10LE;
    const bool planar8 = f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P;
    if ((!nv12 && !p010 && !planar10 && !planar8) || f->width <= 0 || f->height <= 0 ||
        f->width > 4096 || f->height > 4096) return false;
    width = f->width;
    height = f->height;
    output.resize(static_cast<size_t>(f->width) * f->height * 3);
    uint8_t* dst = output.data();
    const bool limited = f->color_range == AVCOL_RANGE_MPEG && f->format != AV_PIX_FMT_YUVJ420P;
    auto byte = [](float value) { return static_cast<uint8_t>(std::clamp(value, 0.0f, 255.0f) + 0.5f); };
    for (int y = 0; y < f->height; ++y) {
        const uint8_t* rowY = f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0];
        const uint8_t* rowU = f->data[1] + static_cast<ptrdiff_t>(y / 2) * f->linesize[1];
        const uint8_t* rowV = (nv12 || p010) ? nullptr : f->data[2] + static_cast<ptrdiff_t>(y / 2) * f->linesize[2];
        for (int x = 0; x < f->width; ++x) {
            float yy, u, v;
            if (p010 || planar10) {
                const float scale = p010 ? 255.0f / 65535.0f : 255.0f / 1023.0f;
                yy = reinterpret_cast<const uint16_t*>(rowY)[x] * scale;
                u = reinterpret_cast<const uint16_t*>(rowU)[p010 ? (x / 2) * 2 : x / 2] * scale;
                v = reinterpret_cast<const uint16_t*>(p010 ? rowU : rowV)[p010 ? (x / 2) * 2 + 1 : x / 2] * scale;
            } else {
                yy = rowY[x];
                u = rowU[nv12 ? (x / 2) * 2 : x / 2];
                v = nv12 ? rowU[(x / 2) * 2 + 1] : rowV[x / 2];
            }
            yy = limited ? (yy - 16.0f) * (255.0f / 219.0f) : yy;
            u = (u - 127.5f) * (limited ? 255.0f / 224.0f : 1.0f);
            v = (v - 127.5f) * (limited ? 255.0f / 224.0f : 1.0f);
            *dst++ = byte(yy + 1.5748f * v);
            *dst++ = byte(yy - 0.1873f * u - 0.4681f * v);
            *dst++ = byte(yy + 1.8556f * u);
        }
    }
    return true;
}

bool ToRgbAndPpmHeader(const AVFrame* source, std::vector<uint8_t>& rgb, std::string& ppmHeader) {
    int width = 0, height = 0;
    if (!ToRgb(source, rgb, width, height)) return false;
    ppmHeader = "P6\n" + std::to_string(width) + " " + std::to_string(height) + "\n255\n";
    return true;
}

PSECURITY_DESCRIPTOR UserOnlySecurity() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return nullptr;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<uint8_t> bytes(size);
    const bool ok = GetTokenInformation(token, TokenUser, bytes.data(), size, &size) != FALSE;
    CloseHandle(token);
    if (!ok) return nullptr;
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid, &sid)) return nullptr;
    const std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return nullptr;
    return descriptor;
}
}

struct FrameServer::Impl {
    mutable std::mutex mutex;
    AVFrame* latest = nullptr;
    uint64_t generation = 1, sequence = 0, receivedMs = 0, decodedMs = 0, instance = 0;
    int width = 0, height = 0;
    bool active = false, paused = false, selfTest = false;
    bool controlReady=false, controlBusy=false, controlFocused=false;
    uint64_t controlTick=0, controlEpoch=1;
    std::string controlPeer, controlSender;
    HANDLE stopEvent = nullptr;
    std::thread worker;

    void Clear() { av_frame_free(&latest); receivedMs = decodedMs = 0; ++generation; }
    bool Available() const {
        return active && !paused && latest && receivedMs && decodedMs >= receivedMs && GetTickCount64() >= decodedMs;
    }
    // Caller holds mutex. Status is available even before the first picture.
    std::string Status() const {
        return "\"protocol\":1,\"source\":\"" + std::string(selfTest ? "selftest" : "airplay") +
            "\",\"receiver_pid\":" + std::to_string(GetCurrentProcessId()) +
            ",\"instance\":\"" + std::to_string(instance) + "\",\"status_tick_ms\":" + std::to_string(GetTickCount64()) +
            ",\"mirror_active\":" + (active?"true":"false") + ",\"mirror_paused\":" + (paused?"true":"false") +
            ",\"control_ready\":" + (controlReady?"true":"false") +
            ",\"control_busy\":" + (controlBusy?"true":"false") +
            ",\"control_focused\":" + (controlFocused?"true":"false") +
            ",\"control_tick_ms\":" + std::to_string(controlTick) +
            ",\"control_epoch\":" + std::to_string(controlEpoch) +
            ",\"control_peer\":\"" + controlPeer + "\",\"control_sender\":\"" + controlSender + "\"";
    }
    std::string Error(const char* reason) const {
        return "{\"ok\":false,\"error\":\"" + std::string(reason) + "\",\"image_bytes\":0," + Status() + "}";
    }

    std::string Snapshot(std::vector<uint8_t>& rgb, std::string& ppmHeader) {
        FrameOwner copy;
        uint64_t gen, seq, received, decoded;
        std::string status;
        uint64_t age=0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!Available()) return Error("no_active_frame");
            copy.value = av_frame_clone(latest);
            gen = generation; seq = sequence; received = receivedMs; decoded = decodedMs;
        }
        if (!copy.value || !ToRgbAndPpmHeader(copy.value, rgb, ppmHeader)) {
            rgb.clear();
            ppmHeader.clear();
            std::lock_guard<std::mutex> lock(mutex);
            return Error("frame_conversion_failed");
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!Available() || gen != generation) {
                rgb.clear();
                ppmHeader.clear();
                return Error("frame_invalidated");
            }
            status=Status();age=GetTickCount64()-received;
        }
        const size_t imageBytes = ppmHeader.size() + rgb.size();
        return "{\"ok\":true," + status + ",\"generation\":" + std::to_string(gen) +
            ",\"sequence\":" + std::to_string(seq) + ",\"received_tick_ms\":" + std::to_string(received) +
            ",\"decoded_tick_ms\":" + std::to_string(decoded) + ",\"source_pts_ns\":" + std::to_string(copy.value->pts) +
            ",\"width\":" + std::to_string(copy.value->width) + ",\"height\":" + std::to_string(copy.value->height) +
            ",\"format\":\"ppm\",\"image_bytes\":" + std::to_string(imageBytes) +
            ",\"frame_age_ms\":" + std::to_string(age) + ",\"frame_fresh\":" + (age<=kMaxAgeMs?"true":"false") + "}";
    }

    bool Complete(HANDLE pipe, OVERLAPPED& ov, BOOL immediate, DWORD timeout, DWORD* count) {
        if (immediate) return GetOverlappedResult(pipe, &ov, count, FALSE) != FALSE;
        if (GetLastError() != ERROR_IO_PENDING) return false;
        HANDLE events[] = {stopEvent, ov.hEvent};
        if (WaitForMultipleObjects(2, events, FALSE, timeout) == WAIT_OBJECT_0 + 1)
            return GetOverlappedResult(pipe, &ov, count, FALSE) != FALSE;
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, count, TRUE); // keep OVERLAPPED alive until cancellation completes
        return false;
    }

    bool WriteSpan(HANDLE pipe, OVERLAPPED& ov, const uint8_t* data, size_t size, uint64_t deadline) {
        size_t offset = 0;
        while (offset < size && GetTickCount64() < deadline) {
            ResetEvent(ov.hEvent);
            DWORD transferred = 0;
            const DWORD count = static_cast<DWORD>(std::min<size_t>(65536, size - offset));
            if (!Complete(pipe, ov, WriteFile(pipe, data + offset, count, &transferred, &ov), 500, &transferred) || !transferred)
                return false;
            offset += transferred;
        }
        return offset == size;
    }

    void Loop(PSECURITY_DESCRIPTOR security) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), security, FALSE};
        const std::wstring name = L"\\\\.\\pipe\\AirWindows.Frames." + std::to_wstring(GetCurrentProcessId());
        // Create the single pipe instance once and reuse it across clients: recreating
        // with FILE_FLAG_FIRST_PIPE_INSTANCE per request fails if the previous client has
        // not closed its handle yet, permanently killing the frame server.
        HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 4096, 1000, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            LOGE("[FRAMES] pipe creation failed: %lu", GetLastError());
            LocalFree(security);
            return;
        }
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event) {
            LOGE("[FRAMES] event creation failed");
            CloseHandle(pipe);
            LocalFree(security);
            return;
        }
        while (WaitForSingleObject(stopEvent, 0) != WAIT_OBJECT_0) {
            OVERLAPPED ov{};
            ov.hEvent = event;
            ResetEvent(event);
            DWORD transferred = 0;
            BOOL connected = ConnectNamedPipe(pipe, &ov);
            const DWORD connectError = connected ? ERROR_SUCCESS : GetLastError();
            const bool ready = connected || connectError == ERROR_PIPE_CONNECTED ||
                (SetLastError(connectError), Complete(pipe, ov, FALSE, INFINITE, &transferred));
            if (ready && WaitForSingleObject(stopEvent, 0) != WAIT_OBJECT_0) {
                std::vector<uint8_t> rgb;
                std::string ppmHeader;
                const std::string meta = Snapshot(rgb, ppmHeader);
                const uint32_t length = static_cast<uint32_t>(meta.size());
                std::vector<uint8_t> prefix(sizeof(length) + meta.size() + ppmHeader.size());
                memcpy(prefix.data(), &length, sizeof(length));
                memcpy(prefix.data() + sizeof(length), meta.data(), meta.size());
                if (!ppmHeader.empty()) memcpy(prefix.data() + sizeof(length) + meta.size(), ppmHeader.data(), ppmHeader.size());
                const uint64_t deadline = GetTickCount64() + 1500;
                bool sent = WriteSpan(pipe, ov, prefix.data(), prefix.size(), deadline);
                if (sent && !rgb.empty()) sent = WriteSpan(pipe, ov, rgb.data(), rgb.size(), deadline);
                // Client acknowledges full receipt. Avoid unbounded FlushFileBuffers.
                if (sent) {
                    char ack = 0;
                    transferred = 0;
                    ResetEvent(ov.hEvent);
                    Complete(pipe, ov, ReadFile(pipe, &ack, 1, &transferred, &ov), 500, &transferred);
                }
            }
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(event);
        CloseHandle(pipe);
        LocalFree(security);
    }
};

FrameServer::FrameServer() : impl_(std::make_unique<Impl>()) {}
FrameServer::~FrameServer() { Stop(); }
void FrameServer::SetControlState(bool ready,bool busy,bool focused,const std::string& peer,const std::string& sender) {
    const auto valid=[](const std::string& token){return token.size()==16 && token.find_first_not_of("0123456789abcdef")==std::string::npos;};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    ready=ready && valid(peer) && valid(sender);
    const std::string selected=ready?peer:"", source=ready?sender:"";
    if(ready!=impl_->controlReady || selected!=impl_->controlPeer || source!=impl_->controlSender)++impl_->controlEpoch;
    impl_->controlReady=ready;impl_->controlBusy=busy;impl_->controlFocused=ready && focused;
    impl_->controlPeer=selected;impl_->controlSender=source;impl_->controlTick=GetTickCount64();
}
bool FrameServer::Start(bool selfTest) {
    auto& s = *impl_;
    if (s.worker.joinable()) return true;
    auto security = UserOnlySecurity();
    if (!security) return false;
    s.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!s.stopEvent) { LocalFree(security); return false; }
    FILETIME time; GetSystemTimeAsFileTime(&time);
    s.instance = (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    s.selfTest = selfTest;
    SetActive(selfTest);
    s.worker = std::thread([&s, security] { s.Loop(security); });
    LOGI("[FRAMES] local user-only pipe: AirWindows.Frames.%lu", GetCurrentProcessId());
    return true;
}
void FrameServer::Stop() {
    auto& s = *impl_;
    if (s.worker.joinable()) { SetEvent(s.stopEvent); s.worker.join(); CloseHandle(s.stopEvent); s.stopEvent = nullptr; }
    std::lock_guard<std::mutex> lock(s.mutex);
    s.active = false; s.paused = false; s.Clear();
}
FrameStamp FrameServer::Stamp() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return {GetTickCount64(), impl_->generation};
}
void FrameServer::Publish(const AVFrame* frame, FrameStamp stamp) {
    auto& s = *impl_;
    // The newest picture is kept whether or not the pipe is open: screenshots and
    // recordings inside the receiver use it too.
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.active || s.paused || stamp.generation != s.generation) return;
    if (s.latest && (s.latest->width != frame->width || s.latest->height != frame->height)) {
        // Dimensions changed without a prior OnVideoSize: advance generation and keep
        // the new frame so a static rotated screen is immediately observable.
        s.Clear();
        s.width = frame->width;
        s.height = frame->height;
    }
    AVFrame* copy = av_frame_clone(frame);
    if (!copy) return;
    av_frame_free(&s.latest); s.latest = copy;
    s.receivedMs = stamp.receivedMs; s.decodedMs = GetTickCount64(); ++s.sequence;
}
void FrameServer::SetActive(bool active) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // Clear any stale pause unconditionally, including on takeover (active -> active).
    if (impl_->active != active || impl_->paused) { impl_->Clear(); impl_->active = active; impl_->paused = false; }
}
void FrameServer::SetPaused(bool paused) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (paused && !impl_->active) return;
    if (impl_->paused != paused) { impl_->paused = paused; impl_->Clear(); }
}
void FrameServer::Invalidate() {
    std::lock_guard<std::mutex> lock(impl_->mutex); impl_->Clear();
}
void FrameServer::SetGeometry(int width, int height) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (width != impl_->width || height != impl_->height) { impl_->Clear(); impl_->width = width; impl_->height = height; }
}
AVFrame* FrameServer::CloneLatest() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->active || impl_->paused || !impl_->latest) return nullptr;
    return av_frame_clone(impl_->latest);
}
bool FrameServer::CopyLatest(std::vector<uint8_t>& rgb, int& width, int& height) {
    FrameOwner copy;
    copy.value = CloneLatest();
    // Converted outside the lock: a GPU picture is read back first, which takes a few milliseconds.
    return copy.value && ToRgb(copy.value, rgb, width, height);
}
