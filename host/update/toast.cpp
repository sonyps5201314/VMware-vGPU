// toast.cpp：见 toast.h。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "toast.h"

#include <roapi.h>
#include <shobjidl.h>
#include <windows.data.xml.dom.h>
#include <windows.foundation.h>
#include <windows.ui.notifications.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>

#include <mutex>
#include <vector>

#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "shell32.lib")

using namespace Microsoft::WRL;
using namespace Microsoft::WRL::Wrappers;
using namespace ABI::Windows::UI::Notifications;
using namespace ABI::Windows::Data::Xml::Dom;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Foundation::Collections;

namespace toast {

namespace {

constexpr wchar_t kGroup[] = L"vgpu";

using ActivatedHandler = ITypedEventHandler<ToastNotification*, IInspectable*>;
using DismissedHandler = ITypedEventHandler<ToastNotification*, ToastDismissedEventArgs*>;
using FailedHandler = ITypedEventHandler<ToastNotification*, ToastFailedEventArgs*>;

std::wstring Escape(const std::wstring& s) {
    std::wstring o;
    for (const wchar_t c : s) {
        switch (c) {
            case L'&': o += L"&amp;"; break;
            case L'<': o += L"&lt;"; break;
            case L'>': o += L"&gt;"; break;
            case L'"': o += L"&quot;"; break;
            case L'\'': o += L"&apos;"; break;
            default: o += c;
        }
    }
    return o;
}

std::wstring Xml(const Spec& s) {
    std::wstring x = L"<toast";
    if (!s.launch.empty()) x += L" launch=\"" + Escape(s.launch) + L"\" activationType=\"foreground\"";
    if (s.longDuration) x += L" duration=\"long\"";
    x += L"><visual><binding template=\"ToastGeneric\">";
    x += L"<text>" + Escape(s.title) + L"</text>";
    if (!s.body.empty()) x += L"<text>" + Escape(s.body) + L"</text>";
    if (s.progress) {
        x += L"<progress title=\"" + Escape(s.progressTitle) +
             L"\" value=\"{progressValue}\" valueStringOverride=\"{progressValueString}\" status=\"{progressStatus}\"/>";
    }
    x += L"</binding></visual>";
    if (s.silent) x += L"<audio silent=\"true\"/>";
    if (!s.actions.empty()) {
        x += L"<actions>";
        for (const Action& a : s.actions) {
            x += L"<action content=\"" + Escape(a.label) + L"\" arguments=\"" + Escape(a.argument) +
                 L"\" activationType=\"foreground\"/>";
        }
        x += L"</actions>";
    }
    x += L"</toast>";
    return x;
}

std::wstring FromHString(HSTRING h) {
    UINT32 n = 0;
    const wchar_t* p = WindowsGetStringRawBuffer(h, &n);
    return p ? std::wstring(p, n) : std::wstring();
}

std::wstring Hex(HRESULT hr) {
    wchar_t b[16];
    swprintf_s(b, L"0x%08lx", static_cast<unsigned long>(hr));
    return b;
}

}  // namespace

struct Toaster::Impl {
    bool roInit = false;
    ComPtr<IToastNotificationManagerStatics> manager;
    ComPtr<IToastNotifier> notifier;
    ComPtr<IToastNotification> last;
    UINT32 sequence = 0;
    std::wstring error;
    std::mutex lock;

    ComPtr<INotificationData> Data(const std::vector<std::pair<std::wstring, std::wstring>>& values) {
        ComPtr<IInspectable> inspectable;
        if (FAILED(RoActivateInstance(HStringReference(RuntimeClass_Windows_UI_Notifications_NotificationData).Get(), &inspectable))) {
            return nullptr;
        }
        ComPtr<INotificationData> data;
        if (FAILED(inspectable.As(&data))) return nullptr;
        ComPtr<IMap<HSTRING, HSTRING>> map;
        if (FAILED(data->get_Values(&map))) return nullptr;
        for (const auto& [k, v] : values) {
            boolean replaced = false;
            map->Insert(HStringReference(k.c_str()).Get(), HStringReference(v.c_str()).Get(), &replaced);
        }
        data->put_SequenceNumber(++sequence);
        return data;
    }
};

void RegisterAppId(const std::wstring& displayName, const std::wstring& iconPath) {
    const std::wstring key = std::wstring(L"Software\\Classes\\AppUserModelId\\") + kAppId;
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"DisplayName", REG_SZ, displayName.c_str(),
                    static_cast<DWORD>((displayName.size() + 1) * sizeof(wchar_t)));
    if (!iconPath.empty()) {
        RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"IconUri", REG_SZ, iconPath.c_str(),
                        static_cast<DWORD>((iconPath.size() + 1) * sizeof(wchar_t)));
    }
    SetCurrentProcessExplicitAppUserModelID(kAppId);
}

std::wstring WrapPath(const std::wstring& path) {
    std::wstring o;
    for (const wchar_t c : path) {
        o += c;
        if (c == L'\\') o += L'\x200B';
    }
    return o;
}

Toaster::Toaster() : d_(std::make_unique<Impl>()) {
    // 已是 STA（界面线程）时返回 RPC_E_CHANGED_MODE，照样能用。
    const HRESULT init = RoInitialize(RO_INIT_MULTITHREADED);
    d_->roInit = SUCCEEDED(init);
    HRESULT hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager).Get(),
                                        IID_PPV_ARGS(&d_->manager));
    if (SUCCEEDED(hr)) hr = d_->manager->CreateToastNotifierWithId(HStringReference(kAppId).Get(), &d_->notifier);
    if (FAILED(hr)) {
        d_->error = L"ToastNotificationManager " + Hex(hr);
        d_->notifier.Reset();
    }
}

Toaster::~Toaster() {
    d_->last.Reset();
    d_->notifier.Reset();
    d_->manager.Reset();
    if (d_->roInit) RoUninitialize();
}

bool Toaster::Ok() const { return d_->notifier != nullptr; }

std::wstring Toaster::LastError() const { return d_->error; }

bool Toaster::Show(const Spec& s, std::function<void(const std::wstring&)> onActivated, std::function<void(Dismissal)> onDismissed) {
    if (!d_->notifier) return false;
    const std::wstring xml = Xml(s);
    ComPtr<IInspectable> inspectable;
    HRESULT hr = RoActivateInstance(HStringReference(RuntimeClass_Windows_Data_Xml_Dom_XmlDocument).Get(), &inspectable);
    ComPtr<IXmlDocument> doc;
    ComPtr<IXmlDocumentIO> io;
    if (SUCCEEDED(hr)) hr = inspectable.As(&doc);
    if (SUCCEEDED(hr)) hr = doc.As(&io);
    if (SUCCEEDED(hr)) hr = io->LoadXml(HStringReference(xml.c_str()).Get());
    ComPtr<IToastNotificationFactory> factory;
    if (SUCCEEDED(hr)) {
        hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotification).Get(),
                                    IID_PPV_ARGS(&factory));
    }
    ComPtr<IToastNotification> t;
    if (SUCCEEDED(hr)) hr = factory->CreateToastNotification(doc.Get(), &t);
    if (FAILED(hr)) {
        d_->error = L"CreateToastNotification " + Hex(hr);
        return false;
    }

    ComPtr<IToastNotification2> t2;
    if (SUCCEEDED(t.As(&t2))) {
        t2->put_Tag(HStringReference(s.tag.c_str()).Get());
        t2->put_Group(HStringReference(kGroup).Get());
        t2->put_SuppressPopup(s.suppressPopup);
    }
    if (s.expireSeconds > 0) {
        ComPtr<IPropertyValueStatics> values;
        if (SUCCEEDED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Foundation_PropertyValue).Get(),
                                             IID_PPV_ARGS(&values)))) {
            FILETIME ft;
            GetSystemTimeAsFileTime(&ft);
            ULARGE_INTEGER u;
            u.LowPart = ft.dwLowDateTime;
            u.HighPart = ft.dwHighDateTime;
            DateTime when;
            when.UniversalTime = static_cast<INT64>(u.QuadPart) + static_cast<INT64>(s.expireSeconds) * 10000000LL;
            ComPtr<IInspectable> boxed;
            ComPtr<IReference<DateTime>> ref;
            if (SUCCEEDED(values->CreateDateTime(when, &boxed)) && SUCCEEDED(boxed.As(&ref))) t->put_ExpirationTime(ref.Get());
        }
    }
    if (s.progress) {
        ComPtr<IToastNotification4> t4;
        if (SUCCEEDED(t.As(&t4))) {
            if (auto data = d_->Data({{L"progressValue", L"indeterminate"}, {L"progressValueString", L""}, {L"progressStatus", L""}})) {
                t4->put_Data(data.Get());
            }
        }
    }

    // 回调里只用值捕获的 std::function；通知对象释放前事件可能还会来。
    auto activated = std::make_shared<std::function<void(const std::wstring&)>>(std::move(onActivated));
    auto dismissed = std::make_shared<std::function<void(Dismissal)>>(std::move(onDismissed));
    EventRegistrationToken token{};
    t->add_Activated(Callback<ActivatedHandler>([activated](IToastNotification*, IInspectable* args) -> HRESULT {
                         std::wstring argument;
                         ComPtr<IInspectable> in(args);
                         ComPtr<IToastActivatedEventArgs> ea;
                         if (in && SUCCEEDED(in.As(&ea))) {
                             HString h;
                             if (SUCCEEDED(ea->get_Arguments(h.GetAddressOf()))) argument = FromHString(h.Get());
                         }
                         if (*activated) (*activated)(argument);
                         return S_OK;
                     }).Get(),
                     &token);
    t->add_Dismissed(Callback<DismissedHandler>([dismissed](IToastNotification*, IToastDismissedEventArgs* e) -> HRESULT {
                         ToastDismissalReason r = ToastDismissalReason_TimedOut;
                         if (e) e->get_Reason(&r);
                         const Dismissal d = r == ToastDismissalReason_UserCanceled      ? Dismissal::UserCanceled
                                             : r == ToastDismissalReason_ApplicationHidden ? Dismissal::ApplicationHidden
                                                                                           : Dismissal::TimedOut;
                         if (*dismissed) (*dismissed)(d);
                         return S_OK;
                     }).Get(),
                     &token);
    t->add_Failed(Callback<FailedHandler>([dismissed](IToastNotification*, IToastFailedEventArgs*) -> HRESULT {
                      if (*dismissed) (*dismissed)(Dismissal::Failed);
                      return S_OK;
                  }).Get(),
                  &token);
    hr = d_->notifier->Show(t.Get());
    if (FAILED(hr)) {
        d_->error = L"Show " + Hex(hr);
        return false;
    }
    std::lock_guard<std::mutex> g(d_->lock);
    d_->last = t;
    return true;
}

bool Toaster::Progress(const std::wstring& tag, double value, const std::wstring& status, const std::wstring& valueText) {
    if (!d_->notifier) return false;
    ComPtr<IToastNotifier2> n2;
    if (FAILED(d_->notifier.As(&n2))) return false;
    wchar_t v[32];
    if (value < 0) wcscpy_s(v, L"indeterminate");
    else swprintf_s(v, L"%.3f", value > 1 ? 1.0 : value);
    auto data = d_->Data({{L"progressValue", v}, {L"progressValueString", valueText}, {L"progressStatus", status}});
    if (!data) return false;
    NotificationUpdateResult r = NotificationUpdateResult_Failed;
    return SUCCEEDED(n2->UpdateWithTagAndGroup(data.Get(), HStringReference(tag.c_str()).Get(), HStringReference(kGroup).Get(), &r)) &&
           r == NotificationUpdateResult_Succeeded;
}

void Toaster::Hide() {
    ComPtr<IToastNotification> t;
    {
        std::lock_guard<std::mutex> g(d_->lock);
        t = d_->last;
    }
    if (d_->notifier && t) d_->notifier->Hide(t.Get());
}

}  // namespace toast
