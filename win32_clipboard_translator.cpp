#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE

#include <windows.h>
#include <shellapi.h>
#include <iostream>
#include <vector>
#include <string>
#include <thread>
#include <mutex>
#include <atomic>
#include <cwctype>
#include <algorithm>

#include "llama.h"
#include "ggml.h"

// Custom window messages
#define WM_USER_SIMPLIFY_PROGRESS (WM_USER + 1)
#define WM_USER_SIMPLIFY_DONE     (WM_USER + 2)
#define WM_USER_TRAYICON          (WM_USER + 10)

// Tray menu IDs
#define ID_TRAY_STATUS   1001
#define ID_TRAY_PAUSE    1002
#define ID_TRAY_TEST     1003
#define ID_TRAY_EXIT     1004

// Global state
HINSTANCE g_hInstance = NULL;
HWND g_hwndPopup = NULL;
NOTIFYICONDATAW g_nid = {0};

std::wstring g_currentOriginalText = L"";
std::wstring g_currentResultText = L"";
std::wstring g_lastClipboardText = L"";

std::atomic<bool> g_isWorking(false);
std::atomic<bool> g_cancelRequested(false);
std::atomic<bool> g_isPaused(false);

std::thread g_workerThread;
std::mutex g_textMutex;
std::mutex g_modelMutex;

llama_model* g_model = nullptr;
llama_context* g_ctx = nullptr;

// Helper: Convert UTF-8 to UTF-16
std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return L"";
    int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), NULL, 0);
    std::wstring result(size, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), &result[0], size);
    return result;
}

// Helper: Convert UTF-16 to UTF-8
std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return "";
    int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), NULL, 0, NULL, NULL);
    std::string result(size, 0);
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), &result[0], size, NULL, NULL);
    return result;
}

// Helper: Locate model file (checks local folder, exe directory, and parent paths)
std::string FindModelPath() {
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(NULL, exePath, MAX_PATH)) {
        char* lastSlash = strrchr(exePath, '\\');
        if (lastSlash) {
            *(lastSlash + 1) = '\0';
            std::string combined = std::string(exePath) + "Qwen2.5-0.5B-Instruct-IQ3_M.gguf";
            DWORD attrib = GetFileAttributesA(combined.c_str());
            if (attrib != INVALID_FILE_ATTRIBUTES && !(attrib & FILE_ATTRIBUTE_DIRECTORY)) {
                return combined;
            }
        }
    }

    const char* candidates[] = {
        "Qwen2.5-0.5B-Instruct-IQ3_M.gguf",
        "../Qwen2.5-0.5B-Instruct-IQ3_M.gguf",
        "../../Qwen2.5-0.5B-Instruct-IQ3_M.gguf",
        "build/Qwen2.5-0.5B-Instruct-IQ3_M.gguf",
        "E:/projects/p.2.1.mypersonaltranslator/with_qwen/Qwen2.5-0.5B-Instruct-IQ3_M.gguf"
    };

    for (const char* path : candidates) {
        DWORD attrib = GetFileAttributesA(path);
        if (attrib != INVALID_FILE_ATTRIBUTES && !(attrib & FILE_ATTRIBUTE_DIRECTORY)) {
            return path;
        }
    }
    return "Qwen2.5-0.5B-Instruct-IQ3_M.gguf";
}

// Free model to achieve strict 0 MB idle RAM footprint
void FreeModel() {
    std::lock_guard<std::mutex> lock(g_modelMutex);
    if (g_ctx) {
        llama_free(g_ctx);
        g_ctx = nullptr;
    }
    if (g_model) {
        llama_model_free(g_model);
        g_model = nullptr;
    }
    llama_backend_free();
}

// Calculate dynamic window height so long paragraphs fit cleanly
int CalculateContentHeight(HWND hwnd, int winWidth, const std::wstring& orig, const std::wstring& simp) {
    HDC hdc = GetDC(hwnd);
    if (!hdc) return 300;

    int textWidth = winWidth - 52; // 26px padding left and right
    RECT rcCalcOrig = { 0, 0, textWidth, 0 };

    HFONT hFontOrig = CreateFontW(17, 0, 0, 0, FW_NORMAL, TRUE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HFONT oldFont = (HFONT)SelectObject(hdc, hFontOrig);
    DrawTextW(hdc, orig.c_str(), -1, &rcCalcOrig, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    int origH = rcCalcOrig.bottom - rcCalcOrig.top;
    if (origH < 22) origH = 22;

    RECT rcCalcSimp = { 0, 0, textWidth, 0 };
    HFONT hFontSimp = CreateFontW(21, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    SelectObject(hdc, hFontSimp);
    DrawTextW(hdc, simp.c_str(), -1, &rcCalcSimp, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    int simpH = rcCalcSimp.bottom - rcCalcSimp.top;
    if (simpH < 26) simpH = 26;

    SelectObject(hdc, oldFont);
    DeleteObject(hFontOrig);
    DeleteObject(hFontSimp);
    ReleaseDC(hwnd, hdc);

    // Padding math: Header label (34) + origH + Divider (20) + Simp label (22) + simpH + Footer (40)
    int totalH = 34 + origH + 20 + 22 + simpH + 40;
    if (totalH < 260) totalH = 260;
    if (totalH > 520) totalH = 520;
    return totalH;
}

// Background simplification worker (supports full paragraphs up to 1000 characters)
void SimplifierWorker(std::string english_input) {
    g_isWorking = true;

    ggml_log_set([](ggml_log_level, const char*, void*) {}, nullptr);
    llama_log_set([](ggml_log_level, const char*, void*) {}, nullptr);

    std::string model_path = FindModelPath();

    std::lock_guard<std::mutex> lock(g_modelMutex);
    if (g_cancelRequested) {
        g_isWorking = false;
        return;
    }

    if (!g_model) {
        llama_backend_init();
        llama_model_params model_params = llama_model_default_params();
        g_model = llama_model_load_from_file(model_path.c_str(), model_params);
        if (!g_model) {
            {
                std::lock_guard<std::mutex> tlock(g_textMutex);
                g_currentResultText = L"[Error: AI model file not found. Ensure Qwen2.5-0.5B-Instruct-IQ3_M.gguf is in the same folder.]";
            }
            PostMessage(g_hwndPopup, WM_USER_SIMPLIFY_DONE, 0, 0);
            g_isWorking = false;
            return;
        }
    }

    if (!g_ctx) {
        llama_context_params ctx_params = llama_context_default_params();
        ctx_params.n_ctx = 1024; // Expanded to 1024 tokens for paragraphs (~16 MB KV cache)
        g_ctx = llama_init_from_model(g_model, ctx_params);
        if (!g_ctx) {
            g_isWorking = false;
            return;
        }
    }

    const llama_vocab* vocab = llama_model_get_vocab(g_model);
    const char* tmpl = llama_model_chat_template(g_model, nullptr);

    std::string user_msg = "Rewrite this in simple, easy-to-understand plain English. Keep it natural, clear, and easy to read:\n\"" + english_input + "\"";
    std::vector<llama_chat_message> chat_msgs = {
        {"system", "You are a friendly reading assistant. Your task is to simplify difficult, complex, or formal English sentences and paragraphs into clear, effortless everyday English. Output only the simplified version directly without introductory remarks or quotes."},
        {"user", user_msg.c_str()}
    };

    std::vector<char> formatted(4096);
    int prompt_len = llama_chat_apply_template(tmpl, chat_msgs.data(), chat_msgs.size(), true, formatted.data(), formatted.size());
    if (prompt_len > (int)formatted.size()) {
        formatted.resize(prompt_len + 1);
        prompt_len = llama_chat_apply_template(tmpl, chat_msgs.data(), chat_msgs.size(), true, formatted.data(), formatted.size());
    }
    std::string prompt(formatted.data(), prompt_len);

    std::vector<llama_token> tokens(prompt.length() + 8);
    int n_tokens = llama_tokenize(vocab, prompt.c_str(), prompt.length(), tokens.data(), tokens.size(), false, true);
    if (n_tokens < 0) {
        tokens.resize(-n_tokens);
        n_tokens = llama_tokenize(vocab, prompt.c_str(), prompt.length(), tokens.data(), tokens.size(), false, true);
    } else {
        tokens.resize(n_tokens);
    }

    llama_sampler* sampler = llama_sampler_chain_init(llama_sampler_chain_default_params());
    llama_sampler_chain_add(sampler, llama_sampler_init_penalties(llama_vocab_n_tokens(vocab), 64, 1.25f, 0.0f, 0.0f));
    llama_sampler_chain_add(sampler, llama_sampler_init_greedy());

    llama_batch batch = llama_batch_get_one(tokens.data(), tokens.size());

    std::string accumulated = "";
    bool started = false;
    llama_token new_token_id = LLAMA_TOKEN_NULL;

    // Up to 180 tokens for full paragraph simplifications
    for (int i = 0; i < 180; i++) {
        if (g_cancelRequested) break;
        if (llama_decode(g_ctx, batch) != 0) break;

        new_token_id = llama_sampler_sample(sampler, g_ctx, -1);
        if (llama_vocab_is_eog(vocab, new_token_id)) break;

        char buf[128];
        int n_chars = llama_token_to_piece(vocab, new_token_id, buf, sizeof(buf), 0, true);
        if (n_chars >= 0) {
            std::string piece(buf, n_chars);
            if (piece.find("<|im_end|>") != std::string::npos || piece.find("<|endoftext|>") != std::string::npos) {
                break;
            }
            if (!piece.empty() && piece != " ") {
                started = true;
            }

            accumulated += piece;

            // Real-time stream to UI
            {
                std::lock_guard<std::mutex> tlock(g_textMutex);
                g_currentResultText = Utf8ToWide(accumulated);
            }
            PostMessage(g_hwndPopup, WM_USER_SIMPLIFY_PROGRESS, 0, 0);
        }

        batch = llama_batch_get_one(&new_token_id, 1);
    }

    llama_sampler_free(sampler);

    // Clean up surrounding quotes
    {
        std::lock_guard<std::mutex> tlock(g_textMutex);
        std::wstring cleaned = g_currentResultText;
        while (!cleaned.empty() && (cleaned.front() == L'"' || cleaned.front() == L' ' || cleaned.front() == L'\n')) {
            cleaned.erase(cleaned.begin());
        }
        while (!cleaned.empty() && (cleaned.back() == L'"' || cleaned.back() == L' ' || cleaned.back() == L'\n')) {
            cleaned.pop_back();
        }
        if (cleaned.empty()) {
            cleaned = Utf8ToWide(english_input);
        }
        g_currentResultText = cleaned;
    }

    PostMessage(g_hwndPopup, WM_USER_SIMPLIFY_DONE, 0, 0);
    g_isWorking = false;
}

// Trigger simplification with auto-resizing window
void TriggerSimplification(const std::wstring& englishText) {
    if (g_isPaused) return;

    g_cancelRequested = true;
    if (g_workerThread.joinable()) {
        g_workerThread.join();
    }
    g_cancelRequested = false;

    {
        std::lock_guard<std::mutex> lock(g_textMutex);
        g_currentOriginalText = englishText;
        g_currentResultText = L"Simplifying into plain English...";
    }

    // Dynamic sizing based on content
    int winWidth = 560;
    int winHeight = CalculateContentHeight(g_hwndPopup, winWidth, g_currentOriginalText, g_currentResultText);

    int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    int x = (screenWidth - winWidth) / 2;
    int y = (screenHeight - winHeight) / 2;

    ShowWindow(g_hwndPopup, SW_SHOWNORMAL);
    SetWindowPos(g_hwndPopup, HWND_TOPMOST, x, y, winWidth, winHeight, SWP_SHOWWINDOW);
    SetForegroundWindow(g_hwndPopup);
    BringWindowToTop(g_hwndPopup);
    InvalidateRect(g_hwndPopup, NULL, TRUE);
    UpdateWindow(g_hwndPopup);

    std::string utf8_input = WideToUtf8(englishText);
    g_workerThread = std::thread(SimplifierWorker, utf8_input);
}

// Initialize system tray icon
void SetupTrayIcon(HWND hwnd) {
    g_nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_INFO;
    g_nid.uCallbackMessage = WM_USER_TRAYICON;
    g_nid.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wcscpy_s(g_nid.szTip, L"Instant Simplifier (Active)");

    // Welcome balloon on launch
    wcscpy_s(g_nid.szInfoTitle, L"Instant Simplifier Active");
    wcscpy_s(g_nid.szInfo, L"Copy any sentence or paragraph (Ctrl + C) to simplify. Click sticky note to close.");
    g_nid.dwInfoFlags = NIIF_INFO;

    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

// Window Procedure for Post-It Popup UI
LRESULT CALLBACK PopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_hwndPopup = hwnd;
            AddClipboardFormatListener(hwnd);
            SetupTrayIcon(hwnd);
            return 0;
        }

        case WM_DESTROY:
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            RemoveClipboardFormatListener(hwnd);
            g_cancelRequested = true;
            if (g_workerThread.joinable()) {
                g_workerThread.join();
            }
            FreeModel();
            PostQuitMessage(0);
            return 0;

        case WM_USER_TRAYICON: {
            if (lParam == WM_RBUTTONUP) {
                POINT pt;
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd);

                HMENU hMenu = CreatePopupMenu();
                AppendMenuW(hMenu, MF_STRING | MF_GRAYED, ID_TRAY_STATUS, 
                    g_isPaused ? L"● Status: Paused" : L"● Status: Active (Listening to Ctrl+C)");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_PAUSE, 
                    g_isPaused ? L"Resume Monitoring" : L"Pause Monitoring");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_TEST, L"Test Sample Sentence");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit Instant Simplifier");

                TrackPopupMenu(hMenu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
                DestroyMenu(hMenu);
            } else if (lParam == WM_LBUTTONDBLCLK) {
                if (!g_currentOriginalText.empty()) {
                    ShowWindow(hwnd, SW_SHOWNORMAL);
                    SetForegroundWindow(hwnd);
                }
            }
            return 0;
        }

        case WM_COMMAND: {
            int wmId = LOWORD(wParam);
            if (wmId == ID_TRAY_PAUSE) {
                g_isPaused = !g_isPaused;
                if (g_isPaused) {
                    wcscpy_s(g_nid.szTip, L"Instant Simplifier (Paused)");
                } else {
                    wcscpy_s(g_nid.szTip, L"Instant Simplifier (Active)");
                }
                Shell_NotifyIconW(NIM_MODIFY, &g_nid);
            } else if (wmId == ID_TRAY_TEST) {
                TriggerSimplification(L"The ending is everything. Plan all the way to it, taking into account all the possible obstacles.");
            } else if (wmId == ID_TRAY_EXIT) {
                DestroyWindow(hwnd);
            }
            return 0;
        }

        case WM_CLIPBOARDUPDATE: {
            if (g_isPaused) return 0;
            if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return 0;

            // Retry opening clipboard to prevent contention
            bool opened = false;
            for (int retry = 0; retry < 5; retry++) {
                if (OpenClipboard(hwnd)) {
                    opened = true;
                    break;
                }
                Sleep(20);
            }
            if (!opened) return 0;

            HANDLE hData = GetClipboardData(CF_UNICODETEXT);
            if (hData) {
                const wchar_t* pText = (const wchar_t*)GlobalLock(hData);
                if (pText) {
                    std::wstring raw = pText;
                    GlobalUnlock(hData);
                    CloseClipboard();

                    while (!raw.empty() && iswspace(raw.front())) raw.erase(raw.begin());
                    while (!raw.empty() && iswspace(raw.back())) raw.pop_back();

                    // Expanded limit to 1,000 characters (~full paragraphs)
                    if (raw.length() >= 5 && raw.length() <= 1000 && raw != g_lastClipboardText) {
                        bool has_alpha = false;
                        for (wchar_t ch : raw) {
                            if (iswalpha(ch)) { has_alpha = true; break; }
                        }
                        if (has_alpha) {
                            g_lastClipboardText = raw;
                            TriggerSimplification(raw);
                        }
                    }
                    return 0;
                }
            }
            CloseClipboard();
            return 0;
        }

        case WM_USER_SIMPLIFY_PROGRESS:
        case WM_USER_SIMPLIFY_DONE: {
            // Auto-adjust height dynamically as text streams in
            RECT curRc;
            GetWindowRect(hwnd, &curRc);
            int winWidth = curRc.right - curRc.left;
            int newHeight = CalculateContentHeight(hwnd, winWidth, g_currentOriginalText, g_currentResultText);
            
            if (abs(newHeight - (curRc.bottom - curRc.top)) > 15) {
                SetWindowPos(hwnd, NULL, curRc.left, curRc.top, winWidth, newHeight, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            InvalidateRect(hwnd, NULL, FALSE);
            UpdateWindow(hwnd);
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
            ShowWindow(hwnd, SW_HIDE);
            std::thread([]() { FreeModel(); }).detach();
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                ShowWindow(hwnd, SW_HIDE);
                std::thread([]() { FreeModel(); }).detach();
            }
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);

            RECT rc;
            GetClientRect(hwnd, &rc);

            HDC memDC = CreateCompatibleDC(hdc);
            HBITMAP memBitmap = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
            HBITMAP oldBitmap = (HBITMAP)SelectObject(memDC, memBitmap);

            // 1. Post-it cream yellow background
            HBRUSH bgBrush = CreateSolidBrush(RGB(255, 255, 238));
            FillRect(memDC, &rc, bgBrush);
            DeleteObject(bgBrush);

            // 2. Subtle warm border
            HPEN borderPen = CreatePen(PS_SOLID, 2, RGB(180, 160, 90));
            HPEN oldPen = (HPEN)SelectObject(memDC, borderPen);
            HBRUSH nullBrush = (HBRUSH)GetStockObject(NULL_BRUSH);
            HBRUSH oldBrush = (HBRUSH)SelectObject(memDC, nullBrush);
            Rectangle(memDC, 1, 1, rc.right - 1, rc.bottom - 1);
            SelectObject(memDC, oldPen);
            SelectObject(memDC, oldBrush);
            DeleteObject(borderPen);

            SetBkMode(memDC, TRANSPARENT);

            std::wstring origText, simpText;
            {
                std::lock_guard<std::mutex> lock(g_textMutex);
                origText = g_currentOriginalText;
                simpText = g_currentResultText;
            }

            int textWidth = rc.right - 52;

            // 3. Label: ORIGINAL
            RECT origLabelRect = { 26, 14, rc.right - 26, 30 };
            HFONT hFontLabel = CreateFontW(13, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            HFONT oldFont = (HFONT)SelectObject(memDC, hFontLabel);
            SetTextColor(memDC, RGB(140, 120, 80));
            DrawTextW(memDC, L"ORIGINAL TEXT:", -1, &origLabelRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

            // 4. Original Text (Italic, muted)
            HFONT hFontOrig = CreateFontW(17, 0, 0, 0, FW_NORMAL, TRUE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            SelectObject(memDC, hFontOrig);
            SetTextColor(memDC, RGB(85, 75, 65));

            RECT rcCalcOrig = { 26, 32, 26 + textWidth, 32 };
            DrawTextW(memDC, origText.c_str(), -1, &rcCalcOrig, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            DrawTextW(memDC, origText.c_str(), -1, &rcCalcOrig, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

            int dividerY = rcCalcOrig.bottom + 12;

            // 5. Divider Line
            HPEN dividerPen = CreatePen(PS_SOLID, 1, RGB(220, 205, 150));
            SelectObject(memDC, dividerPen);
            MoveToEx(memDC, 26, dividerY, NULL);
            LineTo(memDC, rc.right - 26, dividerY);
            DeleteObject(dividerPen);

            // 6. Label: SIMPLIFIED
            int simpLabelY = dividerY + 8;
            RECT simpLabelRect = { 26, simpLabelY, rc.right - 26, simpLabelY + 16 };
            SelectObject(memDC, hFontLabel);
            SetTextColor(memDC, RGB(35, 120, 55));
            DrawTextW(memDC, L"SIMPLIFIED PLAIN ENGLISH:", -1, &simpLabelRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

            // 7. Simplified Text (Large, Clean, Bold)
            int simpTextY = simpLabelY + 20;
            RECT simpTextRect = { 26, simpTextY, 26 + textWidth, rc.bottom - 34 };
            HFONT hFontSimp = CreateFontW(21, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            SelectObject(memDC, hFontSimp);
            SetTextColor(memDC, RGB(20, 20, 20));
            DrawTextW(memDC, simpText.c_str(), -1, &simpTextRect, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

            // 8. Footer Instructions
            RECT footerRect = { 26, rc.bottom - 26, rc.right - 26, rc.bottom - 8 };
            HFONT hFontFooter = CreateFontW(13, 0, 0, 0, FW_NORMAL, TRUE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            SelectObject(memDC, hFontFooter);
            SetTextColor(memDC, RGB(150, 140, 110));
            DrawTextW(memDC, L"(Click anywhere or press Esc to close)", -1, &footerRect, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);

            // Cleanup GDI objects
            SelectObject(memDC, oldFont);
            DeleteObject(hFontLabel);
            DeleteObject(hFontOrig);
            DeleteObject(hFontSimp);
            DeleteObject(hFontFooter);

            BitBlt(hdc, 0, 0, rc.right, rc.bottom, memDC, 0, 0, SRCCOPY);
            SelectObject(memDC, oldBitmap);
            DeleteObject(memBitmap);
            DeleteDC(memDC);

            EndPaint(hwnd, &ps);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    g_hInstance = hInstance;

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = PopupWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"InstantSimplifierStickyPopup";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(NULL_BRUSH);

    if (!RegisterClassExW(&wc)) {
        return 1;
    }

    g_hwndPopup = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        wc.lpszClassName,
        L"Instant Simplifier",
        WS_POPUP,
        0, 0, 560, 300,
        NULL, NULL, hInstance, NULL
    );

    if (!g_hwndPopup) {
        return 1;
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return (int)msg.wParam;
}

int main() {
    return WinMain(GetModuleHandle(NULL), NULL, GetCommandLineA(), SW_SHOW);
}
