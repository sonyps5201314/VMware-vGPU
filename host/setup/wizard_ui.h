// wizard_ui.h：安装程序（vgpu-setup）与新建虚拟机向导（new-macos-vm）共用的窗口排版。
//
// 窗口分成若干页，每页的控件从上往下排（标题、文字、复选框、「标签 输入框 [按钮]」行、分组与单选框、
// 进度条、固定高度的块），底下一条分隔线和右对齐的一排按钮。按窗口所在显示器的 DPI 缩放，
// 窗口宽度固定，高度取 pages 里最高的一页，翻页时不跳。
#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace wui {

std::wstring WindowText(HWND h);
bool Checked(HWND h);
void SetChecked(HWND h, bool on);

struct Item {
    enum Kind {
        Head,        // 粗体标题
        Text,        // 多行文字（空的不占地方）
        Check,       // 复选框（文字可多行）
        Desc,        // 复选框、单选框下面缩进的说明
        Row,         // 「标签 输入框 [按钮]」一行；标签、按钮可空
        GroupBegin,  // 分组框（h 是 BS_GROUPBOX）开始，里面缩进
        Radio,       // 单选框（文字可多行）
        GroupEnd,
        Bar,         // 进度条
        Block,       // 占满宽度、固定高度的控件（日志框、列表）
        Inline,      // 靠左的按钮：连着的几个排在一行，放不下就换行
    };
    Kind kind = Text;
    HWND h = nullptr;
    HWND label = nullptr;   // Row：左边的标签
    HWND button = nullptr;  // Row：右边的按钮
    int size = 0;           // Block：高度；Row：输入框的宽度（0 占满）。96 DPI 像素
    int indent = 0;         // 往右缩进，96 DPI 像素
    bool show = true;
};

struct Form {
    HWND wnd = nullptr;
    UINT dpi = 96;
    HFONT font = nullptr, bold = nullptr;
    HICON bigIcon = nullptr, smallIcon = nullptr;
    int width = 600;         // 客户区宽，96 DPI 像素
    int page = 0;
    std::vector<int> pages;  // 窗口高度取这些页里最高的；空 = 所有页
    std::vector<std::vector<Item>> items, buttons;
    std::vector<HWND> all, heads;
    HWND sep = nullptr;
    int clientH = 0;
    bool placed = false;

    // 窗口建好后调用一次：记下 DPI，建分隔线。
    void Init(HWND w, int pageCount);
    int Px(int v) const { return MulDiv(v, static_cast<int>(dpi), 96); }

    HWND Ctl(const wchar_t* cls, const std::wstring& text, DWORD style, int id = 0, DWORD ex = 0);
    HWND Label(const std::wstring& t);
    HWND Heading(const std::wstring& t);  // 粗体
    HWND CheckBox(const std::wstring& t, int id);
    HWND RadioButton(const std::wstring& t, int id, bool first);
    HWND Button(const std::wstring& t, int id, bool def = false);
    HWND Edit(const std::wstring& t, int id, DWORD style = 0);
    HWND ComboBox(int id, bool editable = false);
    HWND GroupBox(const std::wstring& t);

    Item& Add(int p, Item::Kind k, HWND h, bool show = true);
    Item& AddRow(int p, HWND label, HWND ctl, HWND button = nullptr, int size = 0);
    Item& AddBlock(int p, HWND h, int height);
    void AddButton(int p, HWND h, bool show = true);
    // h 是某项的主控件、标签、按钮，或底下的按钮：所有页里的都改。
    void SetShow(HWND h, bool show);
    void SetShow(int p, HWND h, bool show);

    // 排一页：apply 为 false 时只量高度。返回整个客户区要的高度。
    int Layout(int p, bool apply);
    // 只显示当前页的控件，排好，窗口按最高的一页定大小（第一次时居中到所在显示器的工作区）。
    void Relayout();
    // 翻到某页，焦点给它的默认按钮。
    void Go(int p);
    // 字体（系统的消息字体，标题加粗放大）与图标（setupapi.dll 的安装图标）；建窗口后、DPI 变了以后调用。
    void UseFontsAndIcon();
    // WM_DPICHANGED
    void OnDpiChanged(WPARAM wp, LPARAM lp);
};

}  // namespace wui
