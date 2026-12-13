#include "../host/CapturePolicy.h"

#include <cstdio>
#include <cstdlib>

using namespace tv;

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void testClassifyDuplicationError() {
    // Device lost
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0005u)) == DuplicationErrorKind::DeviceLost);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0007u)) == DuplicationErrorKind::DeviceLost);

    // Transient desktop-switch errors
    CHECK(classifyDuplicationError(static_cast<long>(0x80070005u)) == DuplicationErrorKind::Transient);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0022u)) == DuplicationErrorKind::Transient);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0028u)) == DuplicationErrorKind::Transient);
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0026u)) == DuplicationErrorKind::Transient);

    // Permanent errors
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0004u)) == DuplicationErrorKind::Permanent); // DXGI_ERROR_UNSUPPORTED
    CHECK(classifyDuplicationError(static_cast<long>(0x80070057u)) == DuplicationErrorKind::Permanent); // E_INVALIDARG
    CHECK(classifyDuplicationError(static_cast<long>(0x887A0002u)) == DuplicationErrorKind::Permanent); // DXGI_ERROR_NOT_FOUND
    CHECK(classifyDuplicationError(static_cast<long>(0x80004005u)) == DuplicationErrorKind::Permanent); // E_FAIL
    CHECK(classifyDuplicationError(static_cast<long>(0x80004001u)) == DuplicationErrorKind::Permanent); // E_NOTIMPL
}

static void testDuplicateOutput1AndRefreshPolicy() {
    CHECK(!shouldUseDuplicateOutput1(false));
    CHECK(shouldUseDuplicateOutput1(true));

    CHECK(shouldRetryDuplicateOutputRefresh(static_cast<long>(0x80070057u))); // E_INVALIDARG
    CHECK(shouldRetryDuplicateOutputRefresh(static_cast<long>(0x887A0002u))); // DXGI_ERROR_NOT_FOUND
    CHECK(!shouldRetryDuplicateOutputRefresh(static_cast<long>(0x887A0004u))); // DXGI_ERROR_UNSUPPORTED
    CHECK(!shouldRetryDuplicateOutputRefresh(static_cast<long>(0x80070005u))); // E_ACCESSDENIED
}

static void testDeadlineSurvivesRetries() {
    const uint64_t d1 = startDeadlineOnce(0, 1000, kSecureDesktopGraceMs);
    CHECK(d1 == 3000);
    // Subsequent retries must preserve the original deadline rather than extending it.
    CHECK(startDeadlineOnce(d1, 2500, kSecureDesktopGraceMs) == 3000);
    CHECK(startDeadlineOnce(d1, 4000, kSecureDesktopGraceMs) == 3000);
}

static void testSecureGdiFallbackSecurityBoundaryAndGrace() {
    // Security gate: MUST NOT activate unless thread desktop attachment to secure desktop is verified.
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, false, false));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, true, false));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Transient, true, false));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::DeviceLost, true, true));

    // Verified secure desktop: Permanent activates immediately; Transient waits for grace expiry.
    CHECK(shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, false, true));
    CHECK(shouldActivateSecureGdiFallback(DuplicationErrorKind::Permanent, true, true));
    CHECK(!shouldActivateSecureGdiFallback(DuplicationErrorKind::Transient, false, true));
    CHECK(shouldActivateSecureGdiFallback(DuplicationErrorKind::Transient, true, true));
}

static void testFirstFrameStarvationTimeoutPolicy() {
    // Before grace expiry -> stay on DXGI timeout.
    CHECK(!shouldFallbackFromSecureTimeout(false, false, true));
    // After grace expiry with unverified thread desktop -> MUST NOT fall back to GDI.
    CHECK(!shouldFallbackFromSecureTimeout(false, true, false));
    // After grace expiry with verified secure desktop and zero frames -> fall back to GDI.
    CHECK(shouldFallbackFromSecureTimeout(false, true, true));
    // After a valid frame was received -> ordinary idle timeouts must remain Timeout.
    CHECK(!shouldFallbackFromSecureTimeout(true, true, true));
}

static void testFallbackAdapterSingleShotGuard() {
    CHECK(shouldRecreateForFallbackAdapter(true, false, true, false));
    CHECK(!shouldRecreateForFallbackAdapter(true, false, true, true));   // already using fallback -> no loop
    CHECK(!shouldRecreateForFallbackAdapter(true, true, true, false));   // current adapter already has output
    CHECK(!shouldRecreateForFallbackAdapter(true, false, false, false)); // no other adapter has output
    CHECK(!shouldRecreateForFallbackAdapter(false, false, true, false)); // unlocked desktop
}

static void testRuntimeNonSecureSoftwareGdiFallbackPolicy() {
    CHECK(!shouldFallbackToSoftwareGdiOnDupError(false, false, DuplicationErrorKind::Permanent, true));
    CHECK(!shouldFallbackToSoftwareGdiOnDupError(true, true, DuplicationErrorKind::Permanent, true));
    CHECK(!shouldFallbackToSoftwareGdiOnDupError(true, false, DuplicationErrorKind::DeviceLost, true));

    CHECK(shouldFallbackToSoftwareGdiOnDupError(true, false, DuplicationErrorKind::Permanent, false));
    CHECK(shouldFallbackToSoftwareGdiOnDupError(true, false, DuplicationErrorKind::Permanent, true));
    CHECK(!shouldFallbackToSoftwareGdiOnDupError(true, false, DuplicationErrorKind::Transient, false));
    CHECK(shouldFallbackToSoftwareGdiOnDupError(true, false, DuplicationErrorKind::Transient, true));

    CHECK(!shouldFallbackToSoftwareGdiOnFirstFrameTimeout(true, false, false, false));
    CHECK(shouldFallbackToSoftwareGdiOnFirstFrameTimeout(true, false, false, true));
    CHECK(!shouldFallbackToSoftwareGdiOnFirstFrameTimeout(true, false, true, true));
    CHECK(!shouldFallbackToSoftwareGdiOnFirstFrameTimeout(true, true, false, true));
    CHECK(!shouldFallbackToSoftwareGdiOnFirstFrameTimeout(false, false, false, true));

    uint64_t deadline = 0;
    deadline = startDeadlineOnce(deadline, 1000, kDesktopFallbackGraceMs);
    CHECK(deadline == 3000);
    CHECK(!shouldFallbackBeforeWgcRetry(true, false, DuplicationErrorKind::Permanent, 1000 >= deadline));
    deadline = startDeadlineOnce(deadline, 3000, kDesktopFallbackGraceMs);
    CHECK(deadline == 3000);
    CHECK(shouldFallbackBeforeWgcRetry(true, false, DuplicationErrorKind::Permanent, 3000 >= deadline));
    CHECK(shouldFallbackBeforeWgcRetry(true, false, DuplicationErrorKind::Transient, 3000 >= deadline));
    CHECK(!shouldFallbackBeforeWgcRetry(true, false, DuplicationErrorKind::DeviceLost, 3000 >= deadline));
    CHECK(!shouldFallbackBeforeWgcRetry(true, true, DuplicationErrorKind::Permanent, 3000 >= deadline));

    uint64_t timeoutDeadline = 0;
    timeoutDeadline = startDeadlineOnce(timeoutDeadline, 5000, kDesktopFallbackGraceMs);
    CHECK(!shouldFallbackToSoftwareGdiOnFirstFrameTimeout(true, false, false, 5000 >= timeoutDeadline));
    timeoutDeadline = startDeadlineOnce(timeoutDeadline, 7000, kDesktopFallbackGraceMs);
    CHECK(shouldFallbackToSoftwareGdiOnFirstFrameTimeout(true, false, false, 7000 >= timeoutDeadline));
}

static void testActiveStreamLivenessTimeout() {
    ActiveStreamLivenessState state{};
    CHECK(!isActiveStreamPeerTimedOut(state, 1000, false, 0, 0, 0));
    CHECK(!isActiveStreamPeerTimedOut(state, 1000, true, 0, 0, 10));
    CHECK(!isActiveStreamPeerTimedOut(state, 20000, true, 0, 0, 500));

    CHECK(!isActiveStreamPeerTimedOut(state, 21000, true, 1, 1, 510));
    CHECK(!isActiveStreamPeerTimedOut(state, 25000, true, 2, 2, 600));
    CHECK(!isActiveStreamPeerTimedOut(state, 32000, true, 3, 3, 700));

    CHECK(!isActiveStreamPeerTimedOut(state, 45000, true, 3, 3, 700));
    CHECK(!isActiveStreamPeerTimedOut(state, 52000, true, 3, 3, 705));

    CHECK(!isActiveStreamPeerTimedOut(state, 52500, true, 3, 4, 710));
    CHECK(!isActiveStreamPeerTimedOut(state, 60499, true, 3, 4, 800));

    CHECK(isActiveStreamPeerTimedOut(state, 60500, true, 3, 4, 801));

    ActiveStreamLivenessState paused{};
    CHECK(!isActiveStreamPeerTimedOut(paused, 1000, true, 1, 1, 10));
    CHECK(!isActiveStreamPeerTimedOut(paused, 2000, true, 1, 1, 11));
    CHECK(!isActiveStreamPeerTimedOut(paused, 9000, true, 1, 1, 11));
    CHECK(!isActiveStreamPeerTimedOut(paused, 16999, true, 1, 1, 12));
    CHECK(isActiveStreamPeerTimedOut(paused, 17000, true, 1, 1, 13));
}

int main() {
    testClassifyDuplicationError();
    testDuplicateOutput1AndRefreshPolicy();
    testDeadlineSurvivesRetries();
    testSecureGdiFallbackSecurityBoundaryAndGrace();
    testFirstFrameStarvationTimeoutPolicy();
    testFallbackAdapterSingleShotGuard();
    testRuntimeNonSecureSoftwareGdiFallbackPolicy();
    testActiveStreamLivenessTimeout();
    std::printf("PASS test_capture_policy (%d checks)\n", g_checks);
    return 0;
}
