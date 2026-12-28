/*
 * A new version told when a profile opens: the manager looks for one when it
 * opens, and can stay closed for months. A profile's watcher looks when its
 * Claude has started, at most once a day, and tells it with a Windows
 * notification, once for each version. The notification is the manager's own:
 * the identity of its Start menu shortcut gives it its name and icon, and a
 * place in Windows' settings, where it can be turned off. A click on it opens
 * the manager (notify.c).
 */
#include "app.h"
#include <roapi.h>
#include <winstring.h>
#include <windows.ui.notifications.h>

#define LOOK_MINUTES (24 * 60)
#define LOOK_LOCK    L"Local\\ClaudeDesktopProfilesManager.Announce"
#define NOTICE_CCH   1024

typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlDocument                             XmlDocument;
typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlDocumentIO                           XmlDocumentIO;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotification                    Toast;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationFactory             ToastFactory;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotifier                        ToastNotifier;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics      ToastManager;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics2     ToastManager2;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationHistory             ToastHistory;

/* The SDK only declares these interfaces' ids for C. */
static const IID kXmlDocument = { 0xf7f3a506, 0x1e87, 0x42d6, { 0xbc, 0xfb, 0xb8, 0xc8, 0x09, 0xfa, 0x54, 0x94 } };
static const IID kXmlDocumentIO = { 0x6cd0e74e, 0xee65, 0x4489, { 0x9e, 0xbf, 0xca, 0x43, 0xe8, 0x7b, 0xa6, 0x37 } };
static const IID kToastFactory = { 0x04124b20, 0x82c6, 0x4229, { 0xb1, 0x09, 0xfd, 0x9e, 0xd4, 0x66, 0x2b, 0x53 } };
static const IID kToastManager = { 0x50ac103f, 0xd235, 0x4598, { 0xbb, 0xef, 0x98, 0xfe, 0x4d, 0x1a, 0x3a, 0xd4 } };
static const IID kToastManager2 = { 0x7ab93c52, 0x0e48, 0x4750, { 0xba, 0x9d, 0x1a, 0x41, 0x13, 0x98, 0x18, 0x47 } };

/* `text` as the Windows Runtime takes one: it must outlive `string`. */
typedef struct RuntimeText {
    HSTRING_HEADER header;
    HSTRING        string;
} RuntimeText;

static HRESULT MakeText(RuntimeText *text, const WCHAR *characters)
{
    return WindowsCreateStringReference(characters, (UINT32)wcslen(characters), &text->header, &text->string);
}

static HRESULT ParseXml(const WCHAR *xml, XmlDocument **document)
{
    RuntimeText name, text;
    IInspectable *object = NULL;
    XmlDocumentIO *io = NULL;
    HRESULT hr;
    *document = NULL;
    if (FAILED(hr = MakeText(&name, RuntimeClass_Windows_Data_Xml_Dom_XmlDocument)) || FAILED(hr = MakeText(&text, xml))) return hr;
    hr = RoActivateInstance(name.string, &object);
    if (SUCCEEDED(hr)) hr = object->lpVtbl->QueryInterface(object, &kXmlDocumentIO, (void **)&io);
    if (SUCCEEDED(hr)) hr = io->lpVtbl->LoadXml(io, text.string);
    if (SUCCEEDED(hr)) hr = object->lpVtbl->QueryInterface(object, &kXmlDocument, (void **)document);
    if (io) io->lpVtbl->Release(io);
    if (object) object->lpVtbl->Release(object);
    return hr;
}

static HRESULT ShowToast(const WCHAR *xml)
{
    RuntimeText identity;
    XmlDocument *document = NULL;
    ToastFactory *factory = NULL;
    ToastManager *manager = NULL;
    ToastNotifier *notifier = NULL;
    Toast *toast = NULL;
    HRESULT hr = MakeText(&identity, APP_MANAGER_AUMID);
    if (SUCCEEDED(hr)) hr = ParseXml(xml, &document);
    if (SUCCEEDED(hr)) hr = Util_RuntimeClass(RuntimeClass_Windows_UI_Notifications_ToastNotification, &kToastFactory, (void **)&factory);
    if (SUCCEEDED(hr)) hr = factory->lpVtbl->CreateToastNotification(factory, document, &toast);
    if (SUCCEEDED(hr)) hr = Util_RuntimeClass(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager, &kToastManager, (void **)&manager);
    if (SUCCEEDED(hr)) hr = manager->lpVtbl->CreateToastNotifierWithId(manager, identity.string, &notifier);
    if (SUCCEEDED(hr)) hr = notifier->lpVtbl->Show(notifier, toast);
    if (notifier) notifier->lpVtbl->Release(notifier);
    if (manager) manager->lpVtbl->Release(manager);
    if (toast) toast->lpVtbl->Release(toast);
    if (factory) factory->lpVtbl->Release(factory);
    if (document) document->lpVtbl->Release(document);
    return hr;
}

static BOOL AppendText(WCHAR *xml, size_t cch, const WCHAR *text)
{
    for (; *text; text++) {
        const WCHAR one[2] = { *text, 0 };
        if (FAILED(StringCchCatW(xml, cch, *text == L'&' ? L"&amp;" : *text == L'<' ? L"&lt;" : one))) return FALSE;
    }
    return TRUE;
}

/* Tells of version `version`, silently. */
static void Tell(const WCHAR *version)
{
    WCHAR title[256], xml[NOTICE_CCH] = L"<toast><visual><binding template=\"ToastGeneric\"><text>";
    HRESULT runtime = RoInitialize(RO_INIT_MULTITHREADED), hr = E_FAIL;
    Localize_Init();   /* the language chosen since this process started */
    if (SUCCEEDED(StringCchPrintfW(title, ARRAYSIZE(title), TR(APP_NAME L" %s is available"), version)) && AppendText(xml, ARRAYSIZE(xml), title) &&
        SUCCEEDED(StringCchCatW(xml, ARRAYSIZE(xml), L"</text><text>")) && AppendText(xml, ARRAYSIZE(xml), TR(L"Click to open the manager and update it.")) &&
        SUCCEEDED(StringCchCatW(xml, ARRAYSIZE(xml), L"</text></binding></visual><audio silent=\"true\"/></toast>")))
        hr = ShowToast(xml);
    if (SUCCEEDED(runtime)) RoUninitialize();
    if (SUCCEEDED(hr)) Util_Log(L"version %s is available: told by a notification", version);
    else Util_Log(L"version %s is available: it could not be told (0x%08lX)", version, (unsigned long)hr);
}

/* One look at a time: profiles that open together have a watcher each. */
static DWORD WINAPI LookProc(void *unused)
{
    WCHAR version[32];
    HANDLE lock = Util_Lock(LOOK_LOCK, 0);
    (void)unused;
    if (!lock) return 0;
    Update_CheckNow(LOOK_MINUTES);
    if (Update_MarkTold(version, ARRAYSIZE(version))) Tell(version);
    Util_Unlock(lock);
    return 0;
}

/* A profile's Claude has started. The look ends by itself, or with its process. */
void Announce_Start(void)
{
    HANDLE thread = CreateThread(NULL, 0, LookProc, NULL, 0, NULL);
    if (thread) CloseHandle(thread);
    else Util_Log(L"a new version cannot be looked for (error %lu)", GetLastError());
}

/* What was told goes from Windows' notification center: that version is
 * installed, or the program is being removed. */
void Announce_Clear(void)
{
    RuntimeText identity;
    ToastManager2 *manager = NULL;
    ToastHistory *history = NULL;
    HRESULT runtime, hr;
    if (!Update_WasTold()) return;
    runtime = RoInitialize(RO_INIT_SINGLETHREADED);
    hr = MakeText(&identity, APP_MANAGER_AUMID);
    if (SUCCEEDED(hr)) hr = Util_RuntimeClass(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager, &kToastManager2, (void **)&manager);
    if (SUCCEEDED(hr)) hr = manager->lpVtbl->get_History(manager, &history);
    if (SUCCEEDED(hr)) hr = history->lpVtbl->ClearWithId(history, identity.string);
    if (history) history->lpVtbl->Release(history);
    if (manager) manager->lpVtbl->Release(manager);
    if (SUCCEEDED(runtime)) RoUninitialize();
    if (FAILED(hr)) Util_Log(L"the notification of the new version could not be removed (0x%08lX)", (unsigned long)hr);
}
