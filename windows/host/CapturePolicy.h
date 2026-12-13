#pragma once

#include <cstddef>
#include <cstdint>

namespace tv {

enum class DuplicationErrorKind {
    Transient,
    DeviceLost,
    Permanent,
};

inline constexpr uint64_t kSecureDesktopGraceMs = 2000;
inline constexpr uint64_t kDesktopFallbackGraceMs = 2000;
inline constexpr uint64_t kActiveStreamLivenessTimeoutMs = 8000;

inline DuplicationErrorKind classifyDuplicationError(long hr) {
    const uint32_t code = static_cast<uint32_t>(hr);
    switch (code) {
        case 0x887A0005u: // DXGI_ERROR_DEVICE_REMOVED
        case 0x887A0007u: // DXGI_ERROR_DEVICE_RESET
            return DuplicationErrorKind::DeviceLost;
        case 0x80070005u: // E_ACCESSDENIED
        case 0x887A0022u: // DXGI_ERROR_NOT_CURRENTLY_AVAILABLE
        case 0x887A0028u: // DXGI_ERROR_SESSION_DISCONNECTED
        case 0x887A0026u: // DXGI_ERROR_ACCESS_LOST
            return DuplicationErrorKind::Transient;
        default:
            return DuplicationErrorKind::Permanent;
    }
}

inline bool shouldUseDuplicateOutput1(bool hdr) {
    return hdr;
}

inline bool shouldRetryDuplicateOutputRefresh(long hr) {
    const uint32_t code = static_cast<uint32_t>(hr);
    return code == 0x80070057u // E_INVALIDARG
        || code == 0x887A0002u; // DXGI_ERROR_NOT_FOUND
}

inline uint64_t startDeadlineOnce(uint64_t currentDeadline, uint64_t nowMs, uint64_t windowMs) {
    return currentDeadline != 0 ? currentDeadline : (nowMs + windowMs);
}

inline bool shouldActivateSecureGdiFallback(DuplicationErrorKind kind, bool graceExpired,
                                            bool threadVerifiedOnSecureDesktop) {
    if (!threadVerifiedOnSecureDesktop) return false;
    return kind == DuplicationErrorKind::Permanent
        || (kind == DuplicationErrorKind::Transient && graceExpired);
}

inline bool shouldFallbackFromSecureTimeout(bool receivedFirstFrame, bool graceExpired,
                                            bool threadVerifiedOnSecureDesktop) {
    return !receivedFirstFrame && graceExpired && threadVerifiedOnSecureDesktop;
}

inline bool shouldRecreateForFallbackAdapter(bool isSecure, bool hasOutputOnCurrentAdapter,
                                             bool hasOutputOnOtherAdapter,
                                             bool alreadyUsingFallbackAdapter) {
    return isSecure && !hasOutputOnCurrentAdapter && hasOutputOnOtherAdapter && !alreadyUsingFallbackAdapter;
}

inline bool shouldUseSoftwareGdiFallback(bool isWindowCapture, bool isSoftwareAdapter,
                                         bool d3dVideoInitFailed, bool captureInitFailed) {
    if (isWindowCapture) return false;
    return isSoftwareAdapter || d3dVideoInitFailed || captureInitFailed;
}

inline bool shouldFallbackToSoftwareGdiOnDupError(bool isMonitorCapture, bool isSecureDesktop,
                                                  DuplicationErrorKind kind, bool graceExpired) {
    if (!isMonitorCapture || isSecureDesktop) return false;
    if (kind == DuplicationErrorKind::DeviceLost) return false;
    return kind == DuplicationErrorKind::Permanent
        || (kind == DuplicationErrorKind::Transient && graceExpired);
}

inline bool shouldFallbackBeforeWgcRetry(bool isMonitorCapture, bool isSecureDesktop,
                                         DuplicationErrorKind kind, bool graceExpired) {
    return graceExpired && shouldFallbackToSoftwareGdiOnDupError(isMonitorCapture, isSecureDesktop, kind, true);
}

inline bool shouldFallbackToSoftwareGdiOnFirstFrameTimeout(bool isMonitorCapture, bool isSecureDesktop,
                                                           bool receivedFirstFrame, bool graceExpired) {
    return isMonitorCapture && !isSecureDesktop && !receivedFirstFrame && graceExpired;
}

struct ActiveStreamLivenessState {
    uint64_t lastActivityMs = 0;
    uint64_t lastPeerSignalCount = 0;
    uint64_t lastObservedFramesSent = 0;
    bool sawRtcpRr = false;
};

inline bool isActiveStreamPeerTimedOut(ActiveStreamLivenessState& state, uint64_t nowMs,
                                       bool connected, uint64_t rtcpRrReceived,
                                       uint64_t peerSignalCount, uint64_t framesSent,
                                       uint64_t timeoutMs = kActiveStreamLivenessTimeoutMs) {
    if (!connected) return false;
    if (rtcpRrReceived > 0) state.sawRtcpRr = true;
    if (state.lastActivityMs == 0 || peerSignalCount != state.lastPeerSignalCount) {
        state.lastActivityMs = nowMs;
        state.lastPeerSignalCount = peerSignalCount;
        state.lastObservedFramesSent = framesSent;
        return false;
    }
    if (!state.sawRtcpRr || framesSent <= state.lastObservedFramesSent) {
        state.lastActivityMs = nowMs;
        state.lastObservedFramesSent = framesSent;
        return false;
    }
    state.lastObservedFramesSent = framesSent;
    return nowMs >= state.lastActivityMs && (nowMs - state.lastActivityMs) >= timeoutMs;
}

inline void bgraToNv12Bt709(const uint8_t* bgra, int srcStride, int width, int height, uint8_t* nv12) {
    const int dstW = width & ~1;
    const int dstH = height & ~1;
    if (!bgra || !nv12 || dstW < 2 || dstH < 2 || srcStride < dstW * 4) return;
    auto clampU8 = [](int v, int lo, int hi) -> uint8_t {
        return static_cast<uint8_t>(v < lo ? lo : (v > hi ? hi : v));
    };
    auto luma = [&](int r, int g, int b) -> uint8_t {
        return clampU8(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16, 16, 235);
    };
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + static_cast<size_t>(dstW) * static_cast<size_t>(dstH);
    for (int y = 0; y < dstH; y += 2) {
        const uint8_t* s0 = bgra + static_cast<size_t>(y) * static_cast<size_t>(srcStride);
        const uint8_t* s1 = s0 + srcStride;
        uint8_t* y0 = yPlane + static_cast<size_t>(y) * static_cast<size_t>(dstW);
        uint8_t* y1 = y0 + dstW;
        uint8_t* uv = uvPlane + static_cast<size_t>(y / 2) * static_cast<size_t>(dstW);
        for (int x = 0; x < dstW; x += 2) {
            const uint8_t* p00 = s0 + x * 4;
            const uint8_t* p01 = p00 + 4;
            const uint8_t* p10 = s1 + x * 4;
            const uint8_t* p11 = p10 + 4;
            y0[x]     = luma(p00[2], p00[1], p00[0]);
            y0[x + 1] = luma(p01[2], p01[1], p01[0]);
            y1[x]     = luma(p10[2], p10[1], p10[0]);
            y1[x + 1] = luma(p11[2], p11[1], p11[0]);
            const int b = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
            const int g = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
            const int r = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
            uv[x]     = clampU8(((-26 * r - 86 * g + 112 * b + 128) >> 8) + 128, 16, 240);
            uv[x + 1] = clampU8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128, 16, 240);
        }
    }
}

} // namespace tv
