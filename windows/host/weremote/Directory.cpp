#include "Control.h"
#include "Lock.h"
#include "Directory.h"
#include "Enrollment.h"
#include "Invitation.h"
#include <windows.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include "DirectNetwork.h"
#include <winhttp.h>
#include <charconv>
#include <cstdio>
#include <memory>
#include <string_view>

namespace tv::weremote {
namespace {
// Separate processes, key containers and trust domains. No user profile
// material is ever migrated into the Windows service.
bool machine = false;
HKEY root = HKEY_CURRENT_USER;
const wchar_t* profile = L"Software\\WeRemote\\TailRemote";
const wchar_t* container = L"WeRemote.TailRemote.Directory.v1";
using Cert = std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)>;
using Http = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

int error(const char* msg) {
    std::fprintf(stderr, "WeRemote: %s\n", msg);
    return 1;
}

struct Endpoint {
    std::wstring host;
    INTERNET_PORT port = 443;

    bool parse(std::string_view address) {
        auto sep = address.find(':');
        auto domain = address.substr(0, sep);
        if (domain.empty() || domain.size() > 253 ||
            domain.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.")
                != std::string_view::npos) return false;
        host.assign(domain.begin(), domain.end());
        if (sep == address.npos) return true;
        auto end = address.data() + address.size();
        auto result = std::from_chars(address.data() + sep + 1, end, port);
        return result.ec == std::errc{} && result.ptr == end && port != 0;
    }
};

// The private key stays in the current user's non-exportable Windows key container.
// Only the public DER and destination are stored under HKCU.
CRYPT_KEY_PROV_INFO provider() {
    CRYPT_KEY_PROV_INFO p{};
    p.pwszContainerName = const_cast<LPWSTR>(container);
    p.pwszProvName = const_cast<LPWSTR>(MS_ENH_RSA_AES_PROV_W);
    p.dwProvType = PROV_RSA_AES;
    p.dwKeySpec = AT_KEYEXCHANGE;
    if (machine) p.dwFlags = CRYPT_MACHINE_KEYSET;
    return p;
}

// This local identifier selects the user-authorized password configuration.
// It is not a password or a login credential. Never persist the password here.
std::wstring grantId() {
    wchar_t value[33]{};
    DWORD size = sizeof(value);
    if (RegGetValueW(root, profile, L"Grant", RRF_RT_REG_SZ,
                     nullptr, value, &size) != ERROR_SUCCESS) return {};
    std::wstring id(value);
    return id.size() == 32 && id.find_first_not_of(L"0123456789abcdef") == id.npos ? id : L"";
}

bool forget() {
    for (const auto* name : {L"AvailableGrant", L"PasswordSharing", L"Grant"}) {
        const auto status = RegDeleteKeyValueW(root, profile, name);
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND)
            return false;
    }
    HCRYPTPROV handle{};
    if (!CryptAcquireContextW(&handle, container, MS_ENH_RSA_AES_PROV_W,
                              PROV_RSA_AES, CRYPT_DELETEKEYSET | (machine ? CRYPT_MACHINE_KEYSET : 0)) &&
        GetLastError() != NTE_BAD_KEYSET) return false;
    auto result = RegDeleteKeyValueW(root, profile, L"Identity");
    return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND;
}

bool create(Cert& cert) {
    HCRYPTPROV handle{};
    if (!CryptAcquireContextW(&handle, container, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
                              CRYPT_NEWKEYSET | (machine ? CRYPT_MACHINE_KEYSET : 0))) return false;
    HCRYPTKEY key{};
    BYTE subject[128]{};
    CERT_NAME_BLOB name{sizeof(subject), subject};
    CRYPT_ALGORITHM_IDENTIFIER alg{const_cast<LPSTR>(szOID_RSA_SHA256RSA), {}};
    auto p = provider();
    if (CryptGenKey(handle, AT_KEYEXCHANGE, 2048u << 16, &key) &&
        CertStrToNameW(X509_ASN_ENCODING, L"CN=WeRemote device", CERT_X500_NAME_STR,
                       nullptr, subject, &name.cbData, nullptr)) {
        SYSTEMTIME start{};
        GetSystemTime(&start);
        FILETIME ft{};
        SystemTimeToFileTime(&start, &ft);
        ULARGE_INTEGER ticks{};
        ticks.LowPart = ft.dwLowDateTime;
        ticks.HighPart = ft.dwHighDateTime;
        ticks.QuadPart -= 300ULL * 10000000;
        ft = {ticks.LowPart, ticks.HighPart};
        FileTimeToSystemTime(&ft, &start);
        // RFC 5280 section 4.1.2.5: no scheduled expiry for the enrolled
        // device or its paired lock service. The directory can revoke either.
        SYSTEMTIME end{9999, 12, 0, 31, 23, 59, 59, 0};
        cert.reset(CertCreateSelfSignCertificate(handle, &name, 0, &p, &alg, &start, &end, nullptr));
    }
    if (key) CryptDestroyKey(key);
    CryptReleaseContext(handle, 0);
    if (!cert) forget();
    return bool(cert);
}

bool save(const std::string& address, const Cert& cert) {
    std::string record = address + "\n";
    record.append(reinterpret_cast<const char*>(cert->pbCertEncoded), cert->cbCertEncoded);
    return RegSetKeyValueW(root, profile, L"Identity", REG_BINARY,
                           record.data(), DWORD(record.size())) == ERROR_SUCCESS;
}

bool load(Endpoint& dest, Cert& cert) {
    char buf[8192];
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, profile, L"Identity", RRF_RT_REG_BINARY,
                     nullptr, buf, &size) != ERROR_SUCCESS) return false;
    std::string_view record(buf, size);
    auto sep = record.find('\n');
    if (sep == record.npos || !dest.parse(record.substr(0, sep))) return false;
    record.remove_prefix(sep + 1);
    cert.reset(CertCreateCertificateContext(X509_ASN_ENCODING,
        reinterpret_cast<const BYTE*>(record.data()), DWORD(record.size())));
    auto p = provider();
    return cert && CertSetCertificateContextProperty(cert.get(), CERT_KEY_PROV_INFO_PROP_ID, 0, &p);
}

std::wstring fingerprint(const Cert& cert) {
    BYTE hash[32]{};
    DWORD size=sizeof hash;
    if (!CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM,0,nullptr,cert->pbCertEncoded,
                               cert->cbCertEncoded,hash,&size) || size!=sizeof hash) return {};
    std::wstring out;
    constexpr wchar_t hex[]=L"0123456789abcdef";
    for (BYTE b:hash) {
        out+=hex[b>>4];
        out+=hex[b&15];
    }
    return out;
}

std::wstring panelInstance() {
    FILETIME start{},exitTime{},kernel{},user{};
    if (!GetProcessTimes(GetCurrentProcess(),&start,&exitTime,&kernel,&user)) return {};
    return std::to_wstring(start.dwHighDateTime)+L"-"+std::to_wstring(start.dwLowDateTime);
}

DWORD send(const Endpoint& dest, const Cert& cert, std::string_view code,
           const wchar_t* path, std::wstring headers = {}, Result* result = nullptr, std::string* password = nullptr) {
    // A profile is fixed for the lifetime of the panel. Reuse its TLS
    // connection pool across the short-lived heartbeat worker threads.
    static Http session(WinHttpOpen(L"TailRemote/WeRemote", WINHTTP_ACCESS_TYPE_NO_PROXY,
                             nullptr, nullptr, 0), WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 5000, 5000, 5000, 5000)) return 0;
    Http conn(WinHttpConnect(session.get(), dest.host.c_str(), dest.port, 0), WinHttpCloseHandle);
    if (!conn) return 0;
    Http request(WinHttpOpenRequest(conn.get(), L"POST", path, nullptr, nullptr,
                                   nullptr, WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
    if (!request ||
        !WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) ||
        !WinHttpSetOption(request.get(), WINHTTP_OPTION_CLIENT_CERT_CONTEXT,
                          const_cast<CERT_CONTEXT*>(cert.get()), sizeof(CERT_CONTEXT))) return 0;
    char name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD len = 0;
    if (!code.empty()) {
        len = sizeof(name);
        if (!GetComputerNameA(name, &len)) return 0;
        headers = L"Authorization: Bearer ";
        headers.append(code.begin(), code.end());
        headers += L"\r\n";
    }
    if (machine) headers += L"X-WeRemote-Access: paired-v2\r\n";
#ifdef WEREMOTE_REVISION
    headers += L"X-WeRemote-Revision: " WEREMOTE_REVISION L"\r\n";
#endif
    void* body = len ? name : nullptr;
    if (password && !password->empty()) {
        body = password->data();
        len = static_cast<DWORD>(password->size());
    }
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpSendRequest(request.get(), headers.c_str(), DWORD(headers.size()),
                            body, len, len, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr) ||
        !WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr, &status, &size, nullptr)) {
        std::fprintf(stderr, "WinHTTP %lu\n", GetLastError());
        return 0;
    }
    if (result && status == 204) {
        auto header = [&](const wchar_t* field) -> std::wstring {
            wchar_t value[256]{};
            DWORD bytes = sizeof(value);
            if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CUSTOM, field, value, &bytes, nullptr)) return {};
            return std::wstring(value, bytes / sizeof(wchar_t));
        };
        result->organization = header(L"X-WeRemote-Organization");
        result->request = header(L"X-WeRemote-Request");
        result->control = header(L"X-WeRemote-Mode") == L"control";
        result->grant = header(L"X-WeRemote-Grant");
        result->state = header(L"X-WeRemote-State");
        result->operatorEmail = header(L"X-WeRemote-Operator");
        if (machine && header(L"X-WeRemote-Access") != L"paired-v2") result->grant.clear();
    }
    return status;
}

// TailRemote.exe is a GUI process. Attaching the parent console doesn't
// rebind the C runtime's stdin. Keep actual file/pipe redirection separate.
bool readCode(std::string& code, const char* prompt) {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    const DWORD type = GetFileType(input);
    if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK) {
        while (code.size() < Invitation::maxSize+8) {
            char ch{};
            DWORD n{};
            if (!ReadFile(input, &ch, 1, &n, nullptr)) {
                if (GetLastError() == ERROR_BROKEN_PIPE) break;
                return false;
            }
            if (!n || ch == '\n') break;
            code.push_back(ch);
        }
    } else {
        // Output redirection may have skipped the normal console attachment.
        if (!GetConsoleCP()) AttachConsole(ATTACH_PARENT_PROCESS);
        HANDLE console = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (console == INVALID_HANDLE_VALUE) return false;
        DWORD mode{};
        if (!GetConsoleMode(console, &mode) ||
            !SetConsoleMode(console, (mode | ENABLE_LINE_INPUT) & ~ENABLE_ECHO_INPUT)) {
            CloseHandle(console);
            return false;
        }
        std::fputs(prompt, stderr);
        std::fflush(stderr);
        wchar_t buf[Invitation::maxSize+8]{};
        DWORD n{};
        const BOOL ok = ReadConsoleW(console, buf, ARRAYSIZE(buf), &n, nullptr);
        SetConsoleMode(console, mode);
        CloseHandle(console);
        std::fputs("\n", stderr);
        if (!ok || !n) return false;
        for (DWORD i = 0; i < n && buf[i] != L'\r' && buf[i] != L'\n'; ++i)
            code.push_back(buf[i] < 128 ? char(buf[i]) : '?');
        SecureZeroMemory(buf, sizeof(buf));
    }
    if (code.size() < Invitation::maxSize+8) {
        code.erase(0, code.find_first_not_of(" \t"));
        if (!code.empty()) code.erase(code.find_last_not_of(" \t\r") + 1);
    }
    return !code.empty();
}
} // namespace

void useLockIdentity() {
    machine = true;
    root = HKEY_LOCAL_MACHINE;
    profile = lockProfile;
    container = L"WeRemote.Lock.v1";
}
bool removeLockIdentity() {
    if (!machine || !forget()) return false;
    RegDeleteKeyValueW(root,profile,L"Parent");
    RegDeleteKeyValueW(root,profile,L"ServiceFingerprint");
    return true;
}

// The elevated helper receives only public data. It never has to open
// the interactive user's private key, even with separate admin credentials.
std::wstring lockArguments() {
    if (lockEnabled()) return L"--lock-disable";
    Endpoint dest;
    Cert cert(nullptr, CertFreeCertificateContext);
    if (machine || !hasPassword() || !load(dest,cert)) return {};
    const auto parent=fingerprint(cert);
    if (parent.empty()) return {};
    return L"--lock-settings "+dest.host+L":"+std::to_wstring(dest.port)+L" "+parent;
}

bool createLockIdentity(const std::string& server, const std::wstring& parent) {
    Endpoint dest;
    Cert cert(nullptr, CertFreeCertificateContext);
    if (!machine || !dest.parse(server) || !create(cert)) return false;
    auto put=[](const wchar_t* name,const std::wstring& value) {
        return value.size()==64 && RegSetKeyValueW(root,profile,name,REG_SZ,
            value.c_str(),65*sizeof(wchar_t))==ERROR_SUCCESS;
    };
    if (save(server,cert) && put(L"Parent",parent) && put(L"ServiceFingerprint",fingerprint(cert))) return true;
    removeLockIdentity();
    return false;
}

void controlSocket(HINTERNET ws, std::atomic_bool& stop, Permissions permissions);

void runControl(const std::wstring& id, std::atomic_bool& stop, Permissions permissions) {
    Endpoint dest;
    Cert cert(nullptr, CertFreeCertificateContext);
    if (id.size() != 32 || id.find_first_not_of(L"0123456789abcdef") != id.npos ||
        !load(dest, cert) || stop) return;
    Http session(WinHttpOpen(L"TailRemote/WeRemote", WINHTTP_ACCESS_TYPE_NO_PROXY,
                             nullptr, nullptr, 0), WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 5000, 5000, 5000, 5000)) return;
    Http conn(WinHttpConnect(session.get(), dest.host.c_str(), dest.port, 0), WinHttpCloseHandle);
    if (!conn) return;
    auto path = L"/v1/control/" + id;
    // The process is per-monitor DPI aware. Share only the primary display
    // dimensions and only on the already approved connection.
    const std::wstring display = L"X-WeRemote-Display: " + std::to_wstring(GetSystemMetrics(SM_CXSCREEN)) +
                                 L"x" + std::to_wstring(GetSystemMetrics(SM_CYSCREEN)) + L"\r\n";
    Http req(WinHttpOpenRequest(conn.get(), L"GET", path.c_str(), nullptr, nullptr,
                               nullptr, WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
    if (!req || !WinHttpSetOption(req.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof disabled) ||
        !WinHttpSetOption(req.get(), WINHTTP_OPTION_CLIENT_CERT_CONTEXT,
                          const_cast<CERT_CONTEXT*>(cert.get()), sizeof(CERT_CONTEXT)) ||
        !WinHttpSetOption(req.get(), WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) || stop ||
        !WinHttpSendRequest(req.get(), display.c_str(), static_cast<DWORD>(display.size()), nullptr, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.get(), nullptr) || stop) return;
    HINTERNET ws = WinHttpWebSocketCompleteUpgrade(req.get(), 0);
    if (!ws) return;
    req.reset();
    controlSocket(ws, stop, permissions);
}

std::wstring controller() {
    Cert cert(nullptr, CertFreeCertificateContext);
    Endpoint dest;
    if (!load(dest, cert)) return {};
    return dest.host + (dest.port == 443 ? L"" : L":" + std::to_wstring(dest.port));
}

Result enroll(const std::string& address, const std::string& code) {
    Endpoint dest;
    if (machine || !dest.parse(address) || code.size() != 64 ||
        code.find_first_not_of("0123456789abcdef") != code.npos) return {400};
    Cert cert(nullptr, CertFreeCertificateContext);
    if (!create(cert)) return {409};
    if (!save(address, cert)) {
        forget();
        return {500};
    }
    auto status = send(dest, cert, code, L"/v1/enroll");
    if (status != 201) forget();
    return {status};
}

// The user's switch belongs to a single enrollment and access mode. Keep
// existing password grants compatible. An attended opt-in can never match
// a grant or carry over to another certificate.
static std::wstring availabilityId() {
    if (machine) return {};
    auto grant = grantId();
    if (!grant.empty()) return grant;
    Endpoint dest;
    Cert cert(nullptr, CertFreeCertificateContext);
    if (!load(dest, cert)) return {};
    auto id = fingerprint(cert);
    return id.empty() ? std::wstring{} : L"ask:" + id;
}

bool resumeAvailability() {
    wchar_t value[69]{};
    DWORD size = sizeof(value);
    return RegGetValueW(root, profile, L"AvailableGrant", RRF_RT_REG_SZ,
                        nullptr, value, &size) == ERROR_SUCCESS && value[0] && availabilityId() == value;
}

bool rememberAvailability(bool enabled) {
    if (machine) return false;
    if (!enabled) {
        const auto status = RegDeleteKeyValueW(root, profile, L"AvailableGrant");
        return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
    }
    const auto id = availabilityId();
    return !id.empty() && RegSetKeyValueW(root, profile, L"AvailableGrant", REG_SZ, id.c_str(),
        static_cast<DWORD>((id.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

bool hasPassword() { return !grantId().empty(); }

// One atomic value in the user profile. The two bits apply only to the
// password configuration that was active when the user chose them.
Permissions passwordSharing(const std::wstring& authorizedGrant) {
    if (machine) return {};
    const auto grant = grantId();
    if (grant.empty() || (!authorizedGrant.empty() && authorizedGrant != grant)) return {};
    wchar_t value[36]{}; // 32 hex characters, colon, audio, text, terminator
    DWORD size = sizeof(value);
    if (RegGetValueW(root, profile, L"PasswordSharing", RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS ||
        size != sizeof(value) || !std::wstring_view(value).starts_with(grant + L":") ||
        (value[33] != L'0' && value[33] != L'1') || (value[34] != L'0' && value[34] != L'1')) return {};
    return {value[33] == L'1', value[34] == L'1'};
}

bool rememberPasswordSharing(bool audio, bool clipboard) {
    if (machine) return false;
    const auto grant = grantId();
    if (grant.empty()) return false;
    const auto value = grant + L":" + (audio ? L"1" : L"0") + (clipboard ? L"1" : L"0");
    return RegSetKeyValueW(root, profile, L"PasswordSharing", REG_SZ, value.c_str(),
                           static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

bool profileUsesLock() {
    if (machine || !lockEnabled()) return false;
    Cert cert(nullptr, CertFreeCertificateContext);
    Endpoint dest;
    const auto parent = lockSetting(L"Parent");
    return !parent.empty() && load(dest, cert) && parent == fingerprint(cert);
}

bool forgetProfile() {
    return !machine && !profileUsesLock() && forget();
}

Result respond(Action action, const std::wstring& request, const std::wstring& pin) {
    Cert cert(nullptr, CertFreeCertificateContext);
    Endpoint dest;
    if (!load(dest, cert)) return {401};
    const wchar_t* path = L"/v1/availability";
    std::wstring headers = L"X-WeRemote-Capability: control-v2\r\n";
    if (machine) {
        const auto parent=lockSetting(L"Parent");
        bool locked=false;
        const auto logon=consoleLogon(locked);
        if (action!=Action::Available || parent.empty() || logon.empty() || !locked || !lockEnabled()) return {403};
        headers+=L"X-WeRemote-Parent: "+parent+L"\r\nX-WeRemote-Logon: "+logon+L"\r\n";
        Result out;
        out.status=send(dest,cert,{},L"/v1/lock-availability",headers,&out);
        return out;
    }
    bool onLockScreen=false;
    const auto logon=action==Action::Available ? consoleLogon(onLockScreen) : std::wstring{};
    if (action==Action::Available && !logon.empty()) {
        headers+=onLockScreen ? L"X-WeRemote-Desktop: locked\r\n" : L"X-WeRemote-Desktop: open\r\n";
        static const bool installed=installedCopy();
        const auto service=lockSetting(L"ServiceFingerprint");
        if (installed && lockEnabled() && hasPassword() && !service.empty() && lockSetting(L"Parent")==fingerprint(cert)) {
            headers+=L"X-WeRemote-Link: "+service+L"\r\nX-WeRemote-Logon: "+logon+
                L"\r\nX-WeRemote-Instance: "+panelInstance()+L"\r\n";
        }
    }
    if (action == Action::Password) {
        if (!rememberAvailability(false)) return {500};
        // Forget the previous local opt-in even when the network is down.
        auto deleted = RegDeleteKeyValueW(root, profile, L"PasswordSharing");
        if (deleted != ERROR_SUCCESS && deleted != ERROR_FILE_NOT_FOUND) return {500};
        deleted = RegDeleteKeyValueW(root, profile, L"Grant");
        if (deleted != ERROR_SUCCESS && deleted != ERROR_FILE_NOT_FOUND) return {500};
        Result out;
        std::string secret(pin.begin(), pin.end());
        out.status = send(dest, cert, {}, L"/v1/password", headers, &out, &secret);
        SecureZeroMemory(secret.data(), secret.size());
        if (out.status == 204 && !pin.empty()) {
            if (out.grant.size() != 32 || out.grant.find_first_not_of(L"0123456789abcdef") != out.grant.npos ||
                RegSetKeyValueW(root, profile, L"Grant", REG_SZ,
                                out.grant.c_str(), 33 * sizeof(wchar_t)) != ERROR_SUCCESS) return {500};
        }
        return out;
    }
    const auto grant = grantId();
    if (action == Action::Available && !grant.empty())
        headers += L"X-WeRemote-Grant: " + grant + L"\r\n";
    if (action == Action::Stop) path = L"/v1/unavailable";
    else if (action == Action::Share || action == Action::Approve || action == Action::Decline) {
        if (request.size() != 32 || request.find_first_not_of(L"0123456789abcdef") != request.npos)
            return {400};
        headers += L"X-WeRemote-Request: " + request + L"\r\n";
        path = L"/v1/decline";
        if (action == Action::Share) {
            // Bind the short-lived code to this request. The Direct Network
            // configuration and its reusable token are never read or changed.
            std::string code(pin.begin(), pin.end());
            if (!isShortDirectToken(code)) return {400};
            const std::string proof = std::string(request.begin(), request.end()) + code;
            BYTE hash[32]{};
            DWORD size = sizeof hash;
            if (!CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM, 0, nullptr,
                    reinterpret_cast<const BYTE*>(proof.data()), static_cast<DWORD>(proof.size()),
                    hash, &size) || size != sizeof hash) return {500};
            headers += L"X-WeRemote-Code-Hash: ";
            constexpr wchar_t hex[] = L"0123456789abcdef";
            for (BYTE b : hash) {
                headers += hex[b >> 4];
                headers += hex[b & 15];
            }
            headers += L"\r\n";
            path = L"/v1/share";
        } else if (action == Action::Approve) {
            if (pin.size() != 6 || pin.find_first_not_of(L"0123456789") != pin.npos) return {400};
            headers += L"X-WeRemote-Code: " + pin + L"\r\n";
            path = L"/v1/approve";
        }
    } else if (action != Action::Available) return {400};
    Result result;
    result.status = send(dest, cert, {}, path, headers, &result);
    // A user process never accepts input on behalf of the lock screen.
    if (onLockScreen) {
        result.request.clear();
        result.state.clear();
        result.grant.clear();
    }
    if (action != Action::Available || grant.empty() || result.grant != grant)
        result.grant.clear();
    return result;
}

int directory(const std::vector<std::string>& args) {
    Cert cert(nullptr, CertFreeCertificateContext);
    Endpoint dest;
    if (args.size() == 3 && args[2] == "forget") {
        if (profileUsesLock()) return error("Désactivez d’abord le déverrouillage à distance.");
        if (!forgetProfile()) return error("Suppression impossible.");
        std::puts("Identité locale supprimée. Révoquez aussi le poste dans la console.");
        return 0;
    }
    if (args.size() == 3 && args[2] == "enroll") {
        std::string raw;
        if (!readCode(raw, "Invitation WeRemote (saisie masquée) : ")) return error("Aucune invitation reçue.");
        Invitation invitation;
        const bool valid = invitation.parse(std::wstring(raw.begin(), raw.end()));
        SecureZeroMemory(raw.data(), raw.size());
        if (!valid) return error("Invitation incorrecte ou incomplète.");
        std::string address(invitation.server.begin(), invitation.server.end()), answer;
        std::fprintf(stderr, "Vérifiez le serveur https://%s avant l’inscription.\n", address.c_str());
        if (!readCode(answer, "Tapez OUI pour inscrire ce poste : ") || answer != "OUI")
            return error("Inscription annulée.");
        const auto status = enroll(address, std::string(invitation.code.begin(), invitation.code.end())).status;
        SecureZeroMemory(invitation.code.data(), invitation.code.size() * sizeof(wchar_t));
        if (status == 409) return error("Identité existante ou création impossible.");
        if (status != 201) {
            std::fprintf(stderr, "Échec de l’enregistrement (HTTP %lu).\n", status);
            return 1;
        }
        std::puts("Poste enregistré. Lancez tailremote.com weremote online pour signaler sa présence.");
        return 0;
    }
    if (args.size() == 3 && args[2] == "online") {
        if (!load(dest, cert)) return error("Identité absente. Lancez weremote enroll.");
        std::puts("Présence WeRemote uniquement. Ctrl+C pour arrêter.");
        for (;;) {
            auto status = send(dest, cert, {}, L"/v1/presence");
            if (status == 401 || status == 403) return error("Identité refusée ou révoquée.");
            if (status != 204) std::fprintf(stderr, "Indisponible (HTTP %lu). Nouvel essai dans 15 s.\n", status);
            else std::puts("En ligne");
            std::fflush(stdout);
            Sleep(15000);
        }
    }
    return error("weremote enroll | online | forget");
}
} // namespace tv::weremote
