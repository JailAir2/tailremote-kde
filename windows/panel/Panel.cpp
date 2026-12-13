#include "PanelState.h"
#include "WinFs.h"

namespace panel_ui {

Snapshot model{};
HWND mainWindow = nullptr;
HWND hotButton = nullptr;
ShareTab shareTab = ShareTab::Tailscale;
std::vector<Control> controls(FirstPeer);
int hovered = 0, pressedControl = 0, focused = 0;
int pressedPeerRelay = -1;
int pressedPeerName = -1;
static int hoveredPeerName = -1;
std::wstring copiedPeerDns;
bool keyboardFocus = false;
float tabAnim = 0;
HWND tooltipHwnd = nullptr;
bool startupShowVddGuide = false, startupManualCheck = false, startupSilentCheck = false;
std::string appliedLanguage;
std::optional<QrCode> directQr;
std::wstring directQrText;
int directAddrIndex = 0;
bool directToggleInFlight = false;
std::optional<bool> desiredDirectEnabled;
float currentCardH = 124.0f, targetCardH = 124.0f;
float toggleAnim = 0.0f;
bool userResized = false;
LARGE_INTEGER animLastQpc{}, animQpcFreq{};
bool tsCopied = false, directCopied = false, tsAiCopied = false, dirAiCopied = false;
bool hasFetched = false;
std::optional<bool> pending;
bool discovering = false, stalePeers = false;
std::vector<Peer> peers;
tv::FlatMap<std::wstring, ULONGLONG> connectingPeers;
tv::FlatMap<std::wstring, bool> wakingPeers;
tv::FlatMap<std::wstring, PeerWakeFeedback> peerWakeFeedback;

bool isPeerConnecting(const std::wstring &dns) {
    auto it = connectingPeers.find(dns);
    return it != connectingPeers.end() && GetTickCount64() < it->second;
}
int scrollY = 0;
bool busy = false, settingsBusy = false, serviceBusy = false;
int width = 520, height = 434;
std::optional<QrCode> qr;

static std::vector<int> focusOrder() {
    std::vector<int> order{TabTailscale, TabDirect, WinMinBtn, WinCloseBtn, Copy, TsOpenConsole,
                           TsCopyAiBtn, DirPortPill, DirToggle, DirCopyAiBtn, DirAddrCombo, DirCopyBtn, DirResetBtn};
    for (int id = FirstPeer; id < int(controls.size()); ++id) order.push_back(id);
    order.insert(order.end(), {FooterVersion, RemoteUnlock, Login});
    return order;
}

static int hitPeerRelay(POINT pt) {
    for (size_t i = 0; i < peers.size(); ++i) {
        RECT rc = peerRelayLinkRect(i);
        if (!IsRectEmpty(&rc) && PtInRect(&rc, pt))
            return int(i);
    }
    return -1;
}

static int hitPeerName(POINT pt) {
    for (size_t i = 0; i < peers.size(); ++i) {
        RECT rc = peerNameRect(i);
        if (!IsRectEmpty(&rc) && PtInRect(&rc, pt))
            return int(i);
    }
    return -1;
}

static void syncPeerNameTooltip(int idx) {
    if (!tooltipHwnd)
        return;
    if (idx == hoveredPeerName && idx < 0)
        return;
    hoveredPeerName = idx;
    TOOLINFOW tool{sizeof tool};
    tool.hwnd = window;
    tool.uId = kPeerNameTooltipId;
    if (idx >= 0 && size_t(idx) < peers.size() && !peers[idx].url.empty()) {
        tool.rect = peerNameRect(size_t(idx));
        SendMessageW(tooltipHwnd, TTM_NEWTOOLRECTW, 0, LPARAM(&tool));
        updateTooltipText(int(kPeerNameTooltipId), peers[idx].url);
    } else {
        SendMessageW(tooltipHwnd, TTM_NEWTOOLRECTW, 0, LPARAM(&tool));
        updateTooltipText(int(kPeerNameTooltipId), L"");
    }
}

void openTroubleshootingDocs() {
    const wchar_t *path = L"/docs#troubleshooting";
    if (model.language == "zh-Hans") path = L"/zh/docs#troubleshooting";
    else if (model.language == "zh-Hant") path = L"/zh-tw/docs#troubleshooting";
    else if (model.language == "ja") path = L"/ja/docs#troubleshooting";
    else if (model.language == "ko") path = L"/ko/docs#troubleshooting";
    else if (model.language == "de") path = L"/de/docs#troubleshooting";
    else if (model.language == "fr") path = L"/fr/docs#troubleshooting";
    else if (model.language == "es") path = L"/es/docs#troubleshooting";
    else if (model.language == "pt") path = L"/pt/docs#troubleshooting";
    std::wstring url = std::wstring(L"https://tailremote.com") + path;
    openUrl(url);
}

static int hitControl(POINT pt) {
    for (int id = QR; id < int(controls.size()); ++id) {
        if (id == QR || id == DirQrBtn || (id >= StatusLabel && id < FirstPeer)) continue;
        const auto &c = controls[id];
        if (!c.visible || !PtInRect(&c.rect, pt)) continue;
        if (c.scrollable && (pt.y < px(kHeaderH) || pt.y >= px(height - kFooterH))) continue;
        if (c.scrollable && id < FirstPeer && pt.y >= pxf(82 + currentCardH) - scrollY) continue;
        return id;
    }
    return 0;
}

LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM a, LPARAM b) {
    switch (msg) {
    case WM_CREATE: {
        window = w;
        dpi = GetDpiForWindow(w);
        ensureD2D();
        colors();
        shareTab = loadShareTab();
        currentCardH = (shareTab == ShareTab::Tailscale) ? 120.0f : 72.0f;
        targetCardH = currentCardH;
        toggleAnim = model.directEnabled ? 1.0f : 0.0f;

        tabAnim = shareTab == ShareTab::Direct ? 1.f : 0.f;
        MARGINS margins{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(w, &margins);
        tooltipHwnd = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP,
                                      0, 0, 0, 0, w, nullptr, GetModuleHandleW(nullptr), nullptr);
        for (int id : {int(RemoteUnlock), int(DirPortPill), int(DirResetBtn), int(FooterVersion), int(kPeerNameTooltipId)}) {
            TOOLINFOW tool{sizeof tool};
            tool.uFlags = TTF_SUBCLASS;
            tool.hwnd = w;
            tool.uId = id;
            SendMessageW(tooltipHwnd, TTM_ADDTOOLW, 0, LPARAM(&tool));
        }
        resetRenderCache();
        hasFetched = false;
        fonts();
        model.remoteUnlock = serviceInstalled();
        render(true);
        SetTimer(w, 1, 2000, nullptr);
        SetTimer(w, 3, 8000, nullptr);
        SetTimer(w, 5, (startupManualCheck || startupSilentCheck || startupShowVddGuide) ? 600 : 5000, nullptr);
        SetTimer(w, 6, 24u * 60u * 60u * 1000u, nullptr);
        refresh();
        beginDiscovery();
        return 0;
    }
    case discovered: {
        std::unique_ptr<std::optional<std::vector<Peer>>> result((std::optional<std::vector<Peer>> *)b);
        if (!window || !IsWindow(w) || !result)
            return 0;
        const bool complete = (a != 0);
        if (complete)
            discovering = false;
        showPeers(*result, complete);
        return 0;
    }
    case WM_PAINT:
        paint();
        return 0;
    case WM_GETOBJECT:
        return handlePanelGetObject(w, a, b);
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE: {
        POINT pt{GET_X_LPARAM(b), GET_Y_LPARAM(b)};
        int id = hitControl(pt);
        if (hovered != id) {
            hovered = id;
            InvalidateRect(w, nullptr, FALSE);
        }
        syncPeerNameTooltip(hitPeerName(pt));
        TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, w};
        TrackMouseEvent(&track);
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(b) == HTCLIENT) {
            POINT pt{};
            if (GetCursorPos(&pt) && ScreenToClient(w, &pt) &&
                (hitPeerRelay(pt) >= 0 || hitPeerName(pt) >= 0)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    }
    case WM_MOUSELEAVE:
        hovered = 0;
        syncPeerNameTooltip(-1);
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(b), GET_Y_LPARAM(b)};
        if (int relayIdx = hitPeerRelay(pt); relayIdx >= 0) {
            SetFocus(w);
            pressedPeerRelay = relayIdx;
            pressedPeerName = -1;
            pressedControl = 0;
            keyboardFocus = false;
            SetCapture(w);
            return 0;
        }
        if (int nameIdx = hitPeerName(pt); nameIdx >= 0) {
            SetFocus(w);
            pressedPeerName = nameIdx;
            pressedPeerRelay = -1;
            pressedControl = 0;
            keyboardFocus = false;
            SetCapture(w);
            return 0;
        }
        int id = hitControl(pt);
        if (id && controls[id].enabled) {
            SetFocus(w);
            focused = hovered = pressedControl = id;
            pressedPeerRelay = -1;
            pressedPeerName = -1;
            keyboardFocus = false;
            SetCapture(w);
            InvalidateRect(w, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT pt{GET_X_LPARAM(b), GET_Y_LPARAM(b)};
        int relayIdx = pressedPeerRelay;
        pressedPeerRelay = -1;
        int nameIdx = pressedPeerName;
        pressedPeerName = -1;
        int id = pressedControl;
        pressedControl = 0;
        if (GetCapture() == w) ReleaseCapture();
        hovered = hitControl(pt);
        InvalidateRect(w, nullptr, FALSE);
        if (relayIdx >= 0) {
            if (relayIdx == hitPeerRelay(pt)) openTroubleshootingDocs();
            return 0;
        }
        if (nameIdx >= 0) {
            if (nameIdx == hitPeerName(pt) && size_t(nameIdx) < peers.size() && !peers[nameIdx].url.empty()) {
                copyTextToClipboard(peers[nameIdx].url);
                copiedPeerDns = peers[nameIdx].dns;
                SetTimer(w, 11, 1500, nullptr);
                invalidateControl(FirstPeer + nameIdx);
            }
            return 0;
        }
        if (id == hovered) activate(id);
        return 0;
    }
    case WM_CAPTURECHANGED:
        pressedControl = 0;
        pressedPeerRelay = -1;
        pressedPeerName = -1;
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case WM_KEYDOWN:
        if (a == VK_TAB) {
            auto order = focusOrder();
            std::erase_if(order, [](int id) { return !controls[id].visible || !controls[id].enabled; });
            if (order.empty()) return 0;
            auto it = std::find(order.begin(), order.end(), focused);
            if (GetKeyState(VK_SHIFT) < 0) focused = *(it == order.begin() || it == order.end() ? order.end()-1 : it-1);
            else focused = it == order.end() || it+1 == order.end() ? order.front() : *(it+1);
            keyboardFocus = true;
            const auto &c = controls[focused];
            if (c.scrollable) {
                scrollY += std::min(0L, c.rect.top - px(kHeaderH)) +
                           std::max(0L, c.rect.bottom - px(height - kFooterH));
            }
            layout();
            return 0;
        }
        if (a == VK_SPACE || a == VK_RETURN) {
            if (!(b & (1L << 30))) activate(focused);
            return 0;
        }
        break;
    case WM_SETTINGCHANGE:
    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
        if (window) {
            discardPanelTarget();
            colors();
            fonts();
            layout();
            RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE);
        }
        break;
    case WM_SIZE:
        if (a != SIZE_MINIMIZED && LOWORD(b) > 0 && HIWORD(b) > 0) {
            if (theme.hwndRT && FAILED(theme.hwndRT->Resize(D2D1::SizeU(LOWORD(b), HIWORD(b)))))
                discardPanelTarget();
            layout();
            if (IsWindowVisible(w))
                RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = MulDiv(GET_WHEEL_DELTA_WPARAM(a), px(48), WHEEL_DELTA);
        scrollY = std::clamp(scrollY - delta, 0, maxContentScroll());
        layout();
        return 0;
    }
    case WM_NCCALCSIZE: {
        if (a == TRUE) {
            auto *params = reinterpret_cast<NCCALCSIZE_PARAMS *>(b);
            int curDpi = GetDpiForWindow(w);
            int frameX = GetSystemMetricsForDpi(SM_CXFRAME, curDpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, curDpi);
            int frameY = GetSystemMetricsForDpi(SM_CYFRAME, curDpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, curDpi);
            params->rgrc[0].left += frameX;
            params->rgrc[0].right -= frameX;
            params->rgrc[0].bottom -= frameY;
            return 0;
        }
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(b), GET_Y_LPARAM(b)};
        RECT wr{};
        GetWindowRect(w, &wr);
        int border = px(5);
        if (pt.y >= wr.top && pt.y < wr.top + border)
            return HTTOP;
        if (pt.y <= wr.bottom && pt.y > wr.bottom - border)
            return HTBOTTOM;
        LRESULT hit = DefWindowProcW(w, msg, a, b);
        if (hit == HTCLIENT) {
            ScreenToClient(w, &pt);
            return hitControl(pt) ? HTCLIENT : HTCAPTION;
        }
        if (hit == HTLEFT || hit == HTRIGHT)
            return HTBORDER;
        if (hit == HTTOPLEFT || hit == HTTOPRIGHT)
            return HTTOP;
        if (hit == HTBOTTOMLEFT || hit == HTBOTTOMRIGHT)
            return HTBOTTOM;
        return hit;
    }
    case WM_ENTERSIZEMOVE:
        userResized = true;
        return 0;
    case WM_SIZING: {
        auto *rc = reinterpret_cast<RECT *>(b);
        int frameX = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        int fixedW = px(kDefaultW) + frameX * 2;
        int minH = px(kMinH) + frameY;
        int maxH = px(kMaxH) + frameY;
        rc->right = rc->left + fixedW;
        int curH = rc->bottom - rc->top;
        if (curH < minH) {
            if (a == WMSZ_TOP || a == WMSZ_TOPLEFT || a == WMSZ_TOPRIGHT)
                rc->top = rc->bottom - minH;
            else
                rc->bottom = rc->top + minH;
        } else if (curH > maxH) {
            if (a == WMSZ_TOP || a == WMSZ_TOPLEFT || a == WMSZ_TOPRIGHT)
                rc->top = rc->bottom - maxH;
            else
                rc->bottom = rc->top + maxH;
        }
        return TRUE;
    }
    case WM_GETMINMAXINFO: {
        auto limits = (MINMAXINFO *)b;
        int frameX = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        limits->ptMinTrackSize = {MulDiv(400, dpi, 96) + frameX * 2, MulDiv(315, dpi, 96) + frameY};
        return 0;
    }
    case WM_DPICHANGED: {
        discardPanelTarget();
        if (HIWORD(a) >= 96)
            dpi = HIWORD(a);
        fonts();
        if (auto r = reinterpret_cast<const RECT *>(b)) {
            SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
        } else {
            fitWindowHeight();
        }
        layout();
        RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE);
        return 0;
    }
    case WM_DISPLAYCHANGE: {
        if (window) {
            discardPanelTarget();
            UINT newDpi = GetDpiForWindow(w);
            if (newDpi >= 96)
                dpi = newDpi;
            fonts();
            fitWindowHeight();
            layout();
            RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE);
        }
        return 0;
    }
    case WM_TIMER:
        if (a == 1)
            refresh();
        if (a == 3)
            beginDiscovery(true);
        if (a == 2) {
            tsCopied = false;
            KillTimer(w, 2);
            render();
        }
        if (a == 4) {
            directCopied = false;
            KillTimer(w, 4);
            render();
        }
        if (a == 12) {
            tsAiCopied = false;
            KillTimer(w, 12);
            render();
        }
        if (a == 13) {
            dirAiCopied = false;
            KillTimer(w, 13);
            render();
        }
        if (a == 11) {
            KillTimer(w, 11);
            copiedPeerDns.clear();
            for (int id = FirstPeer; id < int(controls.size()); ++id)
                invalidateControl(id);
        }
        if (a == 9) {
            const ULONGLONG now = GetTickCount64();
            ULONGLONG nextExpiry = 0;
            for (auto it = connectingPeers.begin(); it != connectingPeers.end();) {
                if (now >= it->second) {
                    it = connectingPeers.erase(it);
                } else {
                    if (nextExpiry == 0 || it->second < nextExpiry)
                        nextExpiry = it->second;
                    ++it;
                }
            }
            if (nextExpiry > now)
                SetTimer(w, 9, UINT(nextExpiry - now + 50), nullptr);
            else
                KillTimer(w, 9);
            for (int id = FirstPeer; id < int(controls.size()); ++id)
                invalidateControl(id);
        }
        if (a == 14) {
            const ULONGLONG now = GetTickCount64();
            ULONGLONG nextExpiry = 0;
            bool triggerRefresh = false;
            for (auto it = peerWakeFeedback.begin(); it != peerWakeFeedback.end();) {
                if (now >= it->second.expiresAt) {
                    if (!it->second.isError) triggerRefresh = true;
                    it = peerWakeFeedback.erase(it);
                } else {
                    if (nextExpiry == 0 || it->second.expiresAt < nextExpiry)
                        nextExpiry = it->second.expiresAt;
                    ++it;
                }
            }
            if (nextExpiry > now)
                SetTimer(w, 14, UINT(nextExpiry - now + 50), nullptr);
            else
                KillTimer(w, 14);
            for (int id = FirstPeer; id < int(controls.size()); ++id)
                invalidateControl(id);
            if (triggerRefresh)
                beginDiscovery();
        }
        if (a == 8) {
            if (model.updateState == "verifying" || model.updateState == "installing") {
                dialogs.updateSpinAngle = std::fmod(dialogs.updateSpinAngle + 12.0f, 360.0f);
                invalidateControl(FooterVersion);
            } else {
                KillTimer(w, 8);
            }
        }
        if (a == 7) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            double dtSec = (animQpcFreq.QuadPart > 0 && animLastQpc.QuadPart > 0)
                               ? double(now.QuadPart - animLastQpc.QuadPart) / double(animQpcFreq.QuadPart)
                               : (1.0 / 60.0);
            animLastQpc = now;
            dtSec = std::clamp(dtSec, 0.001, 0.05);

            const float alphaH = 1.0f - std::exp(float(-dtSec * 22.0));
            const float alphaT = 1.0f - std::exp(float(-dtSec * 26.0));
            float targetT = model.directEnabled ? 1.0f : 0.0f;
            float dh = targetCardH - currentCardH;
            float dt = targetT - toggleAnim;
            bool doneH = std::fabs(dh) < 0.5f;
            bool doneT = std::fabs(dt) < 0.01f;
            currentCardH = doneH ? targetCardH : (currentCardH + dh * alphaH);
            toggleAnim = doneT ? targetT : (toggleAnim + dt * alphaT);

            float tabTarget = shareTab == ShareTab::Direct ? 1.f : 0.f;
            bool doneTab = std::fabs(tabTarget - tabAnim) < .01f;
            tabAnim = doneTab ? tabTarget : tabAnim + (tabTarget - tabAnim) * alphaT;
            if (scrollY > maxContentScroll())
                layout();
            else {
                layoutDevices();
                InvalidateRect(w, nullptr, FALSE);
            }
            if (doneH && doneT && doneTab) KillTimer(w, 7);
        }
        if (a == 5) {
            KillTimer(w, 5);
            if (startupShowVddGuide) {
                startupShowVddGuide = false;
                openVddDialog();
            } else {
                bool manual = startupManualCheck;
                startupManualCheck = false;
                startupSilentCheck = false;
                startUpdateCheck(manual);
            }
        }
        if (a == 6) {
            startUpdateCheck(false);
        }
        return 0;
    case vddStageMsg: {
        if (vddWindow && vddStatusLbl) {
            auto key = (a == 0) ? tv::i18n::Key::VddDownloading
                     : (a == 1) ? tv::i18n::Key::VddVerifying
                                : tv::i18n::Key::VddInstalling;
            SetWindowTextW(vddStatusLbl, T(key).c_str());
            InvalidateRect(vddWindow, nullptr, FALSE);
        }
        return 0;
    }
    case vddInstallDone: {
        std::unique_ptr<tv::vdd::InstallResult> res((tv::vdd::InstallResult *)b);
        vddBusy = false;
        if (!window || !IsWindow(w))
            return 0;
        if (res && res->ok) {
            if (vddWindow)
                DestroyWindow(vddWindow);
            refresh();
            return 0;
        }
        if (vddWindow) {
            SetWindowTextW(vddStatusLbl, L"");
            EnableWindow(vddInstallBtn, TRUE);
            EnableWindow(vddCancelBtn, TRUE);
            ShowWindow(vddInstallBtn, SW_SHOWNA);
            ShowWindow(vddCancelBtn, SW_SHOWNA);
            InvalidateRect(vddWindow, nullptr, FALSE);
            UpdateWindow(vddWindow);
        }
        if (res && !res->cancelled) {
            auto body = tv::i18n::format(T(tv::i18n::Key::VddFailedBodyFmt), L"{error}",
                                         tv::i18n::toWide(res->error));
            MessageBoxW(vddWindow ? vddWindow : window, body.c_str(), T(tv::i18n::Key::VddFailedTitle).c_str(),
                        MB_ICONWARNING);
        }
        return 0;
    }
    case vddActionDone: {
        std::unique_ptr<std::wstring> err((std::wstring *)b);
        vddBusy = false;
        if (!window || !IsWindow(w))
            return 0;
        if (err && !err->empty()) {
            auto body = tv::i18n::format(T(tv::i18n::Key::VddFailedBodyFmt), L"{error}", *err);
            MessageBoxW(window, body.c_str(), T(tv::i18n::Key::VddFailedTitle).c_str(), MB_ICONWARNING);
        }
        refresh();
        return 0;
    }
    case triggerManualUpdateCheck:
        startUpdateCheck(true);
        return 0;
    case triggerSilentUpdateCheck:
        startUpdateCheck(false);
        return 0;
    case uiaActivateMsg: {
        if (b) {
            std::unique_ptr<std::wstring> dns(reinterpret_cast<std::wstring *>(b));
            for (size_t i = 0; i < peers.size(); ++i) {
                if (peers[i].dns == *dns) {
                    activate(FirstPeer + int(i));
                    break;
                }
            }
        } else {
            activate(int(a));
        }
        return 0;
    }
    case wakeDone: {
        std::unique_ptr<WakeDonePayload> payload(reinterpret_cast<WakeDonePayload *>(b));
        if (!window || !IsWindow(w) || !payload)
            return 0;
        wakingPeers.erase(payload->key);
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG duration = payload->ok ? 4000 : 5000;
        peerWakeFeedback[payload->key] = {payload->text, !payload->ok, now + duration};
        ULONGLONG nextExpiry = 0;
        for (const auto &kv : peerWakeFeedback) {
            if (kv.second.expiresAt > now && (nextExpiry == 0 || kv.second.expiresAt < nextExpiry))
                nextExpiry = kv.second.expiresAt;
        }
        if (nextExpiry > now)
            SetTimer(w, 14, UINT(nextExpiry - now + 50), nullptr);
        for (int id = FirstPeer; id < int(controls.size()); ++id)
            invalidateControl(id);
        return 0;
    }
    case updateChecked: {
        std::unique_ptr<tv::updater::CheckResult> res((tv::updater::CheckResult *)b);
        updateCheckBusy = false;
        if (!window || !IsWindow(w) || !res)
            return 0;
        bool manual = a != 0;
        if (!res->ok) {
            if (manual) {
                auto body = tv::i18n::format(T(tv::i18n::Key::UpdateCheckFailedBodyFmt), L"{error}",
                                             tv::i18n::toWide(res->error));
                MessageBoxW(window, body.c_str(), T(tv::i18n::Key::UpdateCheckFailedTitle).c_str(), MB_ICONWARNING);
            }
            return 0;
        }
        if (res->updateAvailable) {
            if (!res->info.urls.empty() && !res->info.sha256.empty()) {
                dialogs.activeUpdateInfo = res->info;
            } else {
                dialogs.activeUpdateInfo.reset();
            }
            dialogs.activeUpdateCurrentVer = res->currentVersion;
            if (!dialogs.updateApplyBusy && model.updateState != "downloading" &&
                model.updateState != "verifying" && model.updateState != "installing") {
                model.updateState = "available";
                model.updateCurrent = res->currentVersion;
                model.updateAvailable = res->info.version;
                render();
            }
        } else {
            dialogs.activeUpdateInfo.reset();
            if (!dialogs.updateApplyBusy && model.updateState != "downloading" &&
                model.updateState != "verifying" && model.updateState != "installing" &&
                model.updateState != "idle") {
                model.updateState = "idle";
                model.updateAvailable.clear();
                render();
            }
            if (manual) {
                auto body = tv::i18n::format(T(tv::i18n::Key::UpdateUpToDateBodyFmt), L"{version}",
                                             tv::i18n::toWide(res->currentVersion));
                MessageBoxW(window, body.c_str(), T(tv::i18n::Key::UpdateUpToDateTitle).c_str(), MB_ICONINFORMATION);
            }
        }
        return 0;
    }
    case updateStageMsg: {
        if (!window || !IsWindow(w))
            return 0;
        auto st = static_cast<tv::updater::ApplyStage>(a);
        if (st == tv::updater::ApplyStage::Downloading) {
            model.updateState = "downloading";
            if (b >= 0 && b <= 1000) model.updateProgress = double(b) / 1000.0;
        } else if (st == tv::updater::ApplyStage::Verifying) {
            model.updateState = "verifying";
            model.updateProgress = 1.0;
        } else {
            model.updateState = "installing";
            model.updateProgress = 1.0;
        }
        render();
        return 0;
    }
    case updateApplied: {
        std::unique_ptr<tv::updater::ApplyResult> res((tv::updater::ApplyResult *)b);
        updateApplyBusy = false;
        if (!window || !IsWindow(w))
            return 0;
        if (res && res->ok) {
            DestroyWindow(window);
            return 0;
        }
        model.updateState = "error";
        render();
        return 0;
    }
    case fetched: {
        std::unique_ptr<Snapshot> result((Snapshot *)b);
        busy = false;
        if (a)
            settingsBusy = false;
        if (!window || !IsWindow(w) || !result)
            return 0;
        apply(std::move(*result));
        if (pending)
            refresh();
        return 0;
    }
    case directToggleStepDone: {
        std::unique_ptr<std::wstring> err((std::wstring *)b);
        directToggleInFlight = false;
        if (!window || !IsWindow(w))
            return 0;
        if (desiredDirectEnabled.has_value()) {
            pumpDirectToggleQueue();
        } else {
            if (err && !err->empty()) {
                model.directError = *err;
                render();
            }
            refresh();
        }
        return 0;
    }
    case directDone: {
        std::unique_ptr<std::wstring> err((std::wstring *)b);
        portApplying = false;
        if (!window || !IsWindow(w))
            return 0;
        if (err && !err->empty()) {
            MessageBoxW(window, err->c_str(), T(tv::i18n::Key::AppTitle).c_str(), MB_ICONWARNING);
        }
        refresh();
        return 0;
    }
    case serviceDone: {
        serviceBusy = false;
        if (!window || !IsWindow(w))
            return 0;
        bool enabling = a != 0;
        DWORD err = DWORD(b);
        if (err == 0) {
            wchar_t selfPath[MAX_PATH]{};
            GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
            auto hostExe = tv::fs::join(tv::fs::parentPath(selfPath), L"TailRemote.exe");
            if (tv::fs::exists(hostExe))
                ShellExecuteW(nullptr, L"open", hostExe.c_str(), L"--tray", nullptr, SW_SHOWNORMAL);
        }
        model.remoteUnlock = serviceInstalled();
        render();
        if (err != 0 && err != ERROR_CANCELLED) {
            MessageBoxW(window,
                        T(enabling ? tv::i18n::Key::ErrEnableRemoteUnlock : tv::i18n::Key::ErrDisableRemoteUnlock)
                            .c_str(),
                        T(tv::i18n::Key::AppTitle).c_str(), MB_ICONWARNING);
        }
        refresh();
        return 0;
    }
    case WM_DESTROY:
        for (UINT_PTR tid : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 11u, 12u, 13u, 14u})
            KillTimer(w, tid);
        if (portWindow && IsWindow(portWindow))
            DestroyWindow(portWindow);
        if (vddWindow && IsWindow(vddWindow))
            DestroyWindow(vddWindow);
        if (tooltipHwnd && IsWindow(tooltipHwnd))
            DestroyWindow(tooltipHwnd);
        tooltipHwnd = nullptr;
        discardPanelTarget();
        detachPanelUia(w);
        window = nullptr;
        resetRenderCache();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, a, b);
}
} // namespace panel_ui

using namespace panel_ui;

namespace tv {
int runPanel(HINSTANCE instance, std::wstring_view argStr, int show) {
    if (argStr.find(L"--check-updates-silent") != std::wstring_view::npos)
        startupSilentCheck = true;
    else if (argStr.find(L"--check-updates") != std::wstring_view::npos)
        startupManualCheck = true;
    else if (argStr.find(L"--show-vdd-guide") != std::wstring_view::npos)
        startupShowVddGuide = true;

    std::wstring mutexName = panel::isIsolated()
        ? (L"Local\\TailRemote.NativePanel." + std::to_wstring(panel::apiPort()))
        : L"Local\\TailRemote.NativePanel";
    HANDLE mutex = CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (!mutex)
        return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!panel::isIsolated()) {
            if (auto existing = FindWindowW(mainClass, nullptr)) {
                ShowWindow(existing, IsIconic(existing) ? SW_RESTORE : SW_SHOW);
                SetForegroundWindow(existing);
                if (startupManualCheck)
                    PostMessageW(existing, triggerManualUpdateCheck, 0, 0);
                else if (startupSilentCheck)
                    PostMessageW(existing, triggerSilentUpdateCheck, 0, 0);
            }
        }
        CloseHandle(mutex);
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX cc{sizeof cc, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&cc);
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = instance;
    wc.lpszClassName = mainClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    RegisterClassW(&wc);
    wc.lpfnWndProc = portProc;
    wc.lpszClassName = portClass;
    RegisterClassW(&wc);
    wc.lpfnWndProc = vddProc;
    wc.lpszClassName = vddClass;
    RegisterClassW(&wc);
    dpi = GetDpiForSystem();
    readScale();
    int frameX = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    int initW = px(kDefaultW) + frameX * 2;
    int initH = px(kMinH) + frameY;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    auto w = CreateWindowExW(
        0, mainClass, L"TailRemote",
        WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, std::min<int>(initW, work.right - work.left),
        std::min<int>(initH, work.bottom - work.top), nullptr, nullptr, instance, nullptr);
    if (!w) {
        CoUninitialize();
        CloseHandle(mutex);
        return 1;
    }
    int actualDpi = GetDpiForWindow(w);
    if (actualDpi && actualDpi != dpi) {
        dpi = actualDpi;
        int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
        MONITORINFO mi{sizeof mi};
        if (GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi))
            work = mi.rcWork;
        int correctedW = std::min<int>(px(kDefaultW) + fx * 2, work.right - work.left);
        int correctedH = std::min<int>(px(kMinH) + fy, work.bottom - work.top);
        SetWindowPos(w, nullptr, 0, 0, correctedW, correctedH, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOZORDER);
        fonts();
    } else {
        SetWindowPos(w, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    }
    fitWindowHeight();
    layout();
    ShowWindow(w, show);
    UpdateWindow(w);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (portWindow && (msg.hwnd == portWindow || IsChild(portWindow, msg.hwnd))) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
                DestroyWindow(portWindow);
                continue;
            }
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
                applyPortFromPopover();
                continue;
            }
        }
        if (vddWindow && (msg.hwnd == vddWindow || IsChild(vddWindow, msg.hwnd)) &&
            msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && !vddBusy) {
            DestroyWindow(vddWindow);
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_F5) {
            refresh();
            beginDiscovery();
            continue;
        }
        if (!(portWindow && IsDialogMessageW(portWindow, &msg)) &&
            !(vddWindow && IsDialogMessageW(vddWindow, &msg))) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    releaseRenderResources();
    CoUninitialize();
    CloseHandle(mutex);
    return 0;
}
} // namespace tv
