// wizard_ui.cpp：见 wizard_ui.h。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "wizard_ui.h"

#include <commctrl.h>

#include <algorithm>
#include <utility>

namespace wui {

std::wstring WindowText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n), L'\0');
    if (n) GetWindowTextW(h, s.data(), n + 1);
    s.resize(wcslen(s.c_str()));
    return s;
}

bool Checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }
void SetChecked(HWND h, bool on) { SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }

namespace {

int TextHeight(HDC dc, const std::wstring& s, int width) {
    if (s.empty()) return 0;
    RECT r{0, 0, width, 0};
    DrawTextW(dc, s.c_str(), static_cast<int>(s.size()), &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
    return r.bottom - r.top;
}

int TextWidth(HDC dc, const std::wstring& s) {
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &sz);
    return sz.cx;
}

bool IsCombo(HWND h) {
    wchar_t cls[32] = {};
    GetClassNameW(h, cls, 32);
    return _wcsicmp(cls, WC_COMBOBOXW) == 0;
}

}  // namespace

void Form::Init(HWND w, int pageCount) {
    wnd = w;
    dpi = GetDpiForWindow(w);
    items.assign(static_cast<size_t>(pageCount), {});
    buttons.assign(static_cast<size_t>(pageCount), {});
    sep = Ctl(L"STATIC", L"", SS_ETCHEDHORZ);
}

HWND Form::Ctl(const wchar_t* cls, const std::wstring& text, DWORD style, int id, DWORD ex) {
    const HWND h = CreateWindowExW(ex, cls, text.c_str(), WS_CHILD | style, 0, 0, 0, 0, wnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    all.push_back(h);
    return h;
}

HWND Form::Label(const std::wstring& t) { return Ctl(L"STATIC", t, SS_LEFT | SS_NOPREFIX); }

HWND Form::Heading(const std::wstring& t) {
    const HWND h = Label(t);
    heads.push_back(h);
    return h;
}

HWND Form::CheckBox(const std::wstring& t, int id) { return Ctl(L"BUTTON", t, BS_AUTOCHECKBOX | BS_MULTILINE | WS_TABSTOP, id); }

HWND Form::RadioButton(const std::wstring& t, int id, bool first) {
    return Ctl(L"BUTTON", t, BS_AUTORADIOBUTTON | BS_MULTILINE | WS_TABSTOP | (first ? WS_GROUP : 0), id);
}

HWND Form::Button(const std::wstring& t, int id, bool def) {
    return Ctl(L"BUTTON", t, (def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON) | WS_TABSTOP, id);
}

HWND Form::Edit(const std::wstring& t, int id, DWORD style) {
    return Ctl(L"EDIT", t, ES_AUTOHSCROLL | WS_TABSTOP | style, id, WS_EX_CLIENTEDGE);
}

HWND Form::ComboBox(int id, bool editable) {
    return Ctl(WC_COMBOBOXW, L"", (editable ? CBS_DROPDOWN | CBS_AUTOHSCROLL : CBS_DROPDOWNLIST) | WS_VSCROLL | WS_TABSTOP, id);
}

HWND Form::GroupBox(const std::wstring& t) { return Ctl(L"BUTTON", t, BS_GROUPBOX); }

Item& Form::Add(int p, Item::Kind k, HWND h, bool show) {
    Item it;
    it.kind = k;
    it.h = h;
    it.show = show;
    items[static_cast<size_t>(p)].push_back(it);
    return items[static_cast<size_t>(p)].back();
}

Item& Form::AddRow(int p, HWND label, HWND ctl, HWND button, int size) {
    Item& it = Add(p, Item::Row, ctl);
    it.label = label;
    it.button = button;
    it.size = size;
    return it;
}

Item& Form::AddBlock(int p, HWND h, int height) {
    Item& it = Add(p, Item::Block, h);
    it.size = height;
    return it;
}

void Form::AddButton(int p, HWND h, bool show) {
    Item it;
    it.h = h;
    it.show = show;
    buttons[static_cast<size_t>(p)].push_back(it);
}

void Form::SetShow(HWND h, bool show) {
    for (int p = 0; p < static_cast<int>(items.size()); ++p) SetShow(p, h, show);
}

void Form::SetShow(int p, HWND h, bool show) {
    for (Item& it : items[static_cast<size_t>(p)]) {
        if (it.h == h || (it.label && it.label == h) || (it.button && it.button == h)) it.show = show;
    }
    for (Item& it : buttons[static_cast<size_t>(p)]) {
        if (it.h == h) it.show = show;
    }
}

int Form::Layout(int p, bool apply) {
    const int W = Px(width), m = Px(18), inner = W - 2 * m;
    const HDC dc = GetDC(wnd);
    const HGDIOBJ old = SelectObject(dc, font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    const int line = tm.tmHeight;
    const int check = GetSystemMetricsForDpi(SM_CXMENUCHECK, dpi) + Px(6);
    const int field = line + Px(10);
    const auto place = [&](HWND h, int x, int y, int w, int hh) {
        if (apply && h) SetWindowPos(h, nullptr, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
    };
    const auto buttonWidth = [&](HWND b) { return std::max(Px(92), TextWidth(dc, WindowText(b)) + Px(28)); };
    // 本页各行标签的列宽：最长的那个，至多五分之二
    int labelW = 0;
    for (const Item& it : items[static_cast<size_t>(p)]) {
        if (it.show && it.kind == Item::Row && it.label) labelW = std::max(labelW, TextWidth(dc, WindowText(it.label)));
    }
    labelW = std::min(labelW, inner * 2 / 5);

    const int bh = Px(28);
    int x0 = m, w0 = inner, y = m, groupTop = 0;
    int inlineX = 0;  // 这一行靠左的按钮排到哪了；0 = 不在排按钮
    const auto endInline = [&] {
        if (inlineX) y += bh + Px(10);
        inlineX = 0;
    };
    Item::Kind last = Item::Head;
    for (const Item& it : items[static_cast<size_t>(p)]) {
        if (!it.show) continue;
        const int x = x0 + Px(it.indent), w = w0 - Px(it.indent);
        const Item::Kind prev = std::exchange(last, it.kind);
        if (it.kind != Item::Inline) endInline();
        switch (it.kind) {
            case Item::Head: {
                SelectObject(dc, bold);
                const int h = TextHeight(dc, WindowText(it.h), w);
                SelectObject(dc, font);
                place(it.h, x, y, w, h);
                y += h + Px(12);
                break;
            }
            case Item::Text: {
                const int h = TextHeight(dc, WindowText(it.h), w);
                if (h && prev == Item::Radio) y += Px(6);
                place(it.h, x, y, w, h);
                if (h) y += h + Px(10);
                break;
            }
            case Item::Check: {
                const int h = std::max(line, TextHeight(dc, WindowText(it.h), w - check)) + Px(4);
                place(it.h, x, y, w, h);
                y += h + Px(2);
                break;
            }
            case Item::Desc: {
                const int h = TextHeight(dc, WindowText(it.h), w - check);
                place(it.h, x + check, y, w - check, h);
                if (h) y += h + Px(10);
                break;
            }
            case Item::Row: {
                int cx = x, cw = w;
                if (it.label) {
                    cx = x + labelW + Px(10);
                    cw = w - labelW - Px(10);
                }
                const int bw = it.button ? buttonWidth(it.button) : 0;
                if (it.button) cw -= bw + Px(8);
                if (it.size) cw = std::min(cw, Px(it.size));
                int ch = field;
                if (IsCombo(it.h)) {
                    // 下拉框的窗口高度含展开的列表；选择框的高度由字体定
                    ch = static_cast<int>(SendMessageW(it.h, CB_GETITEMHEIGHT, static_cast<WPARAM>(-1), 0)) + Px(6);
                    place(it.h, cx, y, cw, Px(320));
                    // 可编辑的下拉框挪动、改大小后全选它的文字（看着像选中了）：不在输入时去掉选择
                    const HWND focus = GetFocus();
                    if ((GetWindowLongW(it.h, GWL_STYLE) & 3) == CBS_DROPDOWN && focus != it.h && !IsChild(it.h, focus)) {
                        SendMessageW(it.h, CB_SETEDITSEL, 0, MAKELPARAM(-1, 0));
                    }
                } else {
                    place(it.h, cx, y, cw, ch);
                }
                if (it.label) {
                    const int lh = std::max(line, TextHeight(dc, WindowText(it.label), labelW));
                    place(it.label, x, y + std::max(0, (ch - lh) / 2), labelW, lh);
                }
                if (it.button) place(it.button, x + w - bw, y - Px(1), bw, ch + Px(2));
                y += ch + Px(8);
                break;
            }
            case Item::GroupBegin:
                groupTop = y;
                y += line + Px(6);
                x0 += Px(12);
                w0 -= Px(24);
                break;
            case Item::Radio: {
                const int h = std::max(line, TextHeight(dc, WindowText(it.h), w - check)) + Px(6);
                place(it.h, x, y, w, h);
                y += h;
                break;
            }
            case Item::GroupEnd:
                x0 -= Px(12);
                w0 += Px(24);
                if (prev != Item::Inline && prev != Item::Bar) y += Px(8);  // 按钮、进度条自己下面就空着
                place(it.h, x0, groupTop, w0, y - groupTop);
                y += Px(10);
                break;
            case Item::Bar:
                place(it.h, x, y, w, Px(16));
                y += Px(26);
                break;
            case Item::Block:
                place(it.h, x, y, w, Px(it.size));
                y += Px(it.size) + Px(10);
                break;
            case Item::Inline: {
                const int bw = buttonWidth(it.h);
                if (inlineX && inlineX + bw > w) {
                    y += bh + Px(6);
                    inlineX = 0;
                }
                place(it.h, x + inlineX, y, bw, bh);
                inlineX += bw + Px(8);
                break;
            }
        }
    }
    endInline();
    const int need = y + Px(14) + bh + m;
    if (apply) {
        const int bottom = std::max(need, clientH) - m - bh;
        place(sep, 0, bottom - Px(14), W, Px(2));
        int bx = W - m;
        for (auto it = buttons[static_cast<size_t>(p)].rbegin(); it != buttons[static_cast<size_t>(p)].rend(); ++it) {
            if (!it->show) continue;
            const int bw = buttonWidth(it->h);
            bx -= bw;
            place(it->h, bx, bottom, bw, bh);
            bx -= Px(8);
        }
    }
    SelectObject(dc, old);
    ReleaseDC(wnd, dc);
    return need;
}

void Form::Relayout() {
    int need = 0;
    if (pages.empty()) {
        for (int p = 0; p < static_cast<int>(items.size()); ++p) need = std::max(need, Layout(p, false));
    } else {
        for (int p : pages) need = std::max(need, Layout(p, false));
    }
    clientH = std::max(clientH, need);
    std::vector<HWND> shown;
    for (const Item& it : items[static_cast<size_t>(page)]) {
        if (!it.show) continue;
        shown.push_back(it.h);
        if (it.label) shown.push_back(it.label);
        if (it.button) shown.push_back(it.button);
    }
    for (const Item& it : buttons[static_cast<size_t>(page)]) {
        if (it.show) shown.push_back(it.h);
    }
    shown.push_back(sep);
    for (HWND h : all) ShowWindow(h, std::find(shown.begin(), shown.end(), h) != shown.end() ? SW_SHOWNA : SW_HIDE);
    Layout(page, true);

    RECT rc{0, 0, Px(width), clientH};
    AdjustWindowRectExForDpi(&rc, static_cast<DWORD>(GetWindowLongPtrW(wnd, GWL_STYLE)), FALSE,
                             static_cast<DWORD>(GetWindowLongPtrW(wnd, GWL_EXSTYLE)), dpi);
    const int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    if (!placed) {
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTOPRIMARY), &mi);
        const RECT& wa = mi.rcWork;
        SetWindowPos(wnd, nullptr, wa.left + std::max(0L, (wa.right - wa.left - ww) / 2),
                     wa.top + std::max(0L, (wa.bottom - wa.top - wh) / 2), ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
        placed = true;
    } else {
        SetWindowPos(wnd, nullptr, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    InvalidateRect(wnd, nullptr, TRUE);
}

void Form::Go(int p) {
    page = p;
    Relayout();
    for (const Item& b : buttons[static_cast<size_t>(p)]) {
        if (b.show && (GetWindowLongPtrW(b.h, GWL_STYLE) & BS_DEFPUSHBUTTON) && IsWindowEnabled(b.h)) {
            SetFocus(b.h);
            break;
        }
    }
}

void Form::UseFontsAndIcon() {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
    const HFONT f = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW lf = ncm.lfMessageFont;
    lf.lfHeight = lf.lfHeight * 13 / 10;
    lf.lfWeight = FW_SEMIBOLD;
    const HFONT b = CreateFontIndirectW(&lf);
    for (HWND h : all) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    for (HWND h : heads) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(b), TRUE);
    if (font) DeleteObject(font);
    if (bold) DeleteObject(bold);
    font = f;
    bold = b;
    static const HMODULE res = [] {
        wchar_t path[MAX_PATH];
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (!n || n >= MAX_PATH - 16) return HMODULE{};
        wcscat_s(path, L"\\setupapi.dll");
        return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    }();
    if (!res) return;
    const int big = GetSystemMetricsForDpi(SM_CXICON, dpi), smallPx = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    const auto bi = static_cast<HICON>(LoadImageW(res, MAKEINTRESOURCEW(1), IMAGE_ICON, big, big, 0));
    const auto si = static_cast<HICON>(LoadImageW(res, MAKEINTRESOURCEW(1), IMAGE_ICON, smallPx, smallPx, 0));
    SendMessageW(wnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bi));
    SendMessageW(wnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(si));
    if (bigIcon) DestroyIcon(bigIcon);
    if (smallIcon) DestroyIcon(smallIcon);
    bigIcon = bi;
    smallIcon = si;
}

void Form::OnDpiChanged(WPARAM wp, LPARAM lp) {
    dpi = HIWORD(wp);
    UseFontsAndIcon();
    const RECT* s = reinterpret_cast<const RECT*>(lp);
    SetWindowPos(wnd, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
    clientH = 0;
    Relayout();
}

}  // namespace wui
