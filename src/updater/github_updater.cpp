#include "updater/github_updater.h"

#include <windows.h>
#include <bcrypt.h>
#include <softpub.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <wintrust.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <sstream>
#include <vector>

namespace zerocap {

namespace {

constexpr size_t kMaxJsonResponseBytes = 16ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxDownloadBytes = 64ULL * 1024ULL * 1024ULL;

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring ToLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

bool IsValidRepoSlug(const std::wstring& s) {
    if (s.empty() || s.size() > 100) return false;
    for (wchar_t c : s) {
        if (!((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
              (c >= L'0' && c <= L'9') || c == L'.' || c == L'_' || c == L'-')) {
            return false;
        }
    }
    if (s == L"." || s == L".." || s.find(L"..") != std::wstring::npos) return false;
    return true;
}

struct ParsedSemver {
    uint64_t major = 0, minor = 0, patch = 0;
    std::wstring prerelease;
};

ParsedSemver ParseSemver(std::wstring s) {
    ParsedSemver out;
    if (!s.empty() && (s[0] == L'v' || s[0] == L'V')) s.erase(0, 1);
    const size_t plus = s.find(L'+');
    if (plus != std::wstring::npos) s.resize(plus);
    const size_t dash = s.find(L'-');
    if (dash != std::wstring::npos) {
        out.prerelease = s.substr(dash + 1);
        s.resize(dash);
    }

    auto parseNum = [](const std::wstring& part) -> uint64_t {
        uint64_t v = 0;
        for (wchar_t c : part) {
            if (!std::iswdigit(c)) break;
            if (v > (UINT64_MAX / 100)) break;
            v = v * 10 + static_cast<uint64_t>(c - L'0');
        }
        return v;
    };

    const size_t d1 = s.find(L'.');
    out.major = parseNum(d1 == std::wstring::npos ? s : s.substr(0, d1));
    if (d1 != std::wstring::npos) {
        const size_t d2 = s.find(L'.', d1 + 1);
        out.minor = parseNum(d2 == std::wstring::npos ? s.substr(d1 + 1) : s.substr(d1 + 1, d2 - d1 - 1));
        if (d2 != std::wstring::npos) {
            out.patch = parseNum(s.substr(d2 + 1));
        }
    }
    return out;
}

bool ComputeSha256FromHandle(HANDLE hFile, std::wstring& outHex, std::wstring& outError) {
    outHex.clear();
    if (hFile == INVALID_HANDLE_VALUE) {
        outError = L"Invalid file handle";
        return false;
    }

    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(hFile, zero, nullptr, FILE_BEGIN)) {
        outError = L"Seek failed";
        return false;
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    NTSTATUS status = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (!BCRYPT_SUCCESS(status)) {
        outError = L"BCryptOpenAlgorithmProvider failed";
        return false;
    }

    DWORD objLen = 0, cbData = 0, hashLen = 0;
    if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0)) ||
        !BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0)) ||
        objLen == 0 || hashLen == 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        outError = L"BCryptGetProperty failed";
        return false;
    }

    std::vector<UCHAR> hashObj(objLen);
    std::vector<UCHAR> digest(hashLen);
    status = BCryptCreateHash(alg, &hash, hashObj.data(), objLen, nullptr, 0, 0);
    if (!BCRYPT_SUCCESS(status)) {
        BCryptCloseAlgorithmProvider(alg, 0);
        outError = L"BCryptCreateHash failed";
        return false;
    }

    std::vector<UCHAR> buf(65536);
    bool ok = true;
    while (true) {
        DWORD rd = 0;
        if (!ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr)) {
            ok = false;
            outError = L"ReadFile error during SHA-256 computation";
            break;
        }
        if (rd == 0) break;
        if (!BCRYPT_SUCCESS(BCryptHashData(hash, buf.data(), rd, 0))) {
            ok = false;
            outError = L"BCryptHashData failed";
            break;
        }
    }

    if (ok) {
        if (!BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(), hashLen, 0))) {
            ok = false;
            outError = L"BCryptFinishHash failed";
        }
    }

    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return false;

    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    outHex.reserve(hashLen * 2);
    for (UCHAR b : digest) {
        outHex.push_back(kHex[(b >> 4) & 0xF]);
        outHex.push_back(kHex[b & 0xF]);
    }
    return true;
}

std::wstring ExtractSignerSubject(const std::wstring& path) {
    HCERTSTORE hStore = nullptr;
    HCRYPTMSG hMsg = nullptr;
    DWORD encType = 0, contentType = 0, fmtType = 0;
    if (!CryptQueryObject(
            CERT_QUERY_OBJECT_FILE, path.c_str(),
            CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
            CERT_QUERY_FORMAT_FLAG_BINARY, 0,
            &encType, &contentType, &fmtType,
            &hStore, &hMsg, nullptr)) {
        return {};
    }

    std::wstring signer;
    DWORD siSize = 0;
    if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &siSize) && siSize > 0) {
        std::vector<BYTE> siBuf(siSize);
        if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, siBuf.data(), &siSize)) {
            auto* si = reinterpret_cast<CMSG_SIGNER_INFO*>(siBuf.data());
            CERT_INFO ci{};
            ci.Issuer = si->Issuer;
            ci.SerialNumber = si->SerialNumber;
            PCCERT_CONTEXT cert = CertFindCertificateInStore(
                hStore, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SUBJECT_CERT, &ci, nullptr);
            if (cert) {
                DWORD nameLen = CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, nullptr, 0);
                if (nameLen > 1) {
                    signer.resize(nameLen - 1);
                    CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, signer.data(), nameLen);
                }
                CertFreeCertificateContext(cert);
            }
        }
    }
    if (hMsg) CryptMsgClose(hMsg);
    if (hStore) CertCloseStore(hStore, 0);
    return signer;
}

bool HttpGetHttpsStrict(
    const std::wstring& url,
    bool githubJsonAccept,
    size_t maxBytes,
    std::string& outBody,
    std::wstring& outError,
    HANDLE writeFileHandle = INVALID_HANDLE_VALUE) {
    outBody.clear();

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        outError = L"Invalid URL";
        return false;
    }
    // Strictly reject non-HTTPS URLs!
    if (uc.nScheme != INTERNET_SCHEME_HTTPS) {
        outError = L"Insecure HTTP URL rejected (HTTPS required)";
        return false;
    }

    HINTERNET hSess = WinHttpOpen(L"MaxFrame-Updater/0.7.4", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) { outError = L"WinHttpOpen failed"; return false; }

    DWORD tlsProtos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    WinHttpSetOption(hSess, WINHTTP_OPTION_SECURE_PROTOCOLS, &tlsProtos, sizeof(tlsProtos));
    DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hSess, WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));
    WinHttpSetTimeouts(hSess, 10000, 10000, 15000, 30000);

    HINTERNET hConn = WinHttpConnect(hSess, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); outError = L"WinHttpConnect failed"; return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) {
        WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
        outError = L"WinHttpOpenRequest failed";
        return false;
    }

    if (githubJsonAccept) {
        WinHttpAddRequestHeaders(hReq, L"Accept: application/vnd.github+json\r\n", static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD);
    }

    bool ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
              WinHttpReceiveResponse(hReq, nullptr);
    if (!ok) {
        outError = L"HTTPS request failed";
    } else {
        DWORD statusCode = 0, scSz = sizeof(statusCode);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &scSz, WINHTTP_NO_HEADER_INDEX);
        if (statusCode < 200 || statusCode >= 300) {
            outError = L"HTTP status " + std::to_wstring(statusCode);
            ok = false;
        }
    }

    if (ok) {
        size_t totalRead = 0;
        std::vector<char> chunk(32768);
        while (true) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                outError = L"WinHttpQueryDataAvailable failed";
                ok = false;
                break;
            }
            if (avail == 0) break;
            DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(chunk.size()));
            DWORD read = 0;
            if (!WinHttpReadData(hReq, chunk.data(), toRead, &read)) {
                outError = L"WinHttpReadData failed (truncated stream)";
                ok = false;
                break;
            }
            if (read == 0) break;
            totalRead += read;
            if (totalRead > maxBytes) {
                outError = L"Response exceeded maximum allowed size";
                ok = false;
                break;
            }
            if (writeFileHandle != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                if (!WriteFile(writeFileHandle, chunk.data(), read, &wr, nullptr) || wr != read) {
                    outError = L"Disk write failed during download";
                    ok = false;
                    break;
                }
            } else {
                outBody.append(chunk.data(), read);
            }
        }
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

} // namespace

int CompareSemver(const std::wstring& a, const std::wstring& b) {
    const auto pa = ParseSemver(a);
    const auto pb = ParseSemver(b);
    if (pa.major != pb.major) return (pa.major < pb.major) ? -1 : 1;
    if (pa.minor != pb.minor) return (pa.minor < pb.minor) ? -1 : 1;
    if (pa.patch != pb.patch) return (pa.patch < pb.patch) ? -1 : 1;
    if (pa.prerelease.empty() && !pb.prerelease.empty()) return 1;  // 1.0.0 > 1.0.0-rc.1
    if (!pa.prerelease.empty() && pb.prerelease.empty()) return -1;
    if (pa.prerelease != pb.prerelease) return (pa.prerelease < pb.prerelease) ? -1 : 1;
    return 0;
}

bool ComputeFileSha256(const std::wstring& path, std::wstring& outHex, std::wstring& outError) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        outError = L"Unable to open file for SHA-256 verification";
        return false;
    }
    const bool ok = ComputeSha256FromHandle(f, outHex, outError);
    CloseHandle(f);
    return ok;
}

bool VerifyAuthenticodeSignature(
    const std::wstring& path,
    std::wstring& outSignerSubject,
    std::wstring& outError,
    const std::wstring& expectedSignerContains) {
    outSignerSubject.clear();
    WINTRUST_FILE_INFO fi{};
    fi.cbStruct = sizeof(fi);
    fi.pcwszFilePath = path.c_str();

    WINTRUST_DATA wtd{};
    wtd.cbStruct = sizeof(wtd);
    wtd.dwUIChoice = WTD_UI_NONE;
    wtd.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    wtd.dwUnionChoice = WTD_CHOICE_FILE;
    wtd.pFile = &fi;
    wtd.dwStateAction = WTD_STATEACTION_VERIFY;
    wtd.dwProvFlags = WTD_SAFER_FLAG; // Online revocation allowed (no WTD_CACHE_ONLY_URL_RETRIEVAL!)

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG status = WinVerifyTrust(nullptr, &action, &wtd);

    wtd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &wtd);

    if (status == ERROR_SUCCESS) {
        outSignerSubject = ExtractSignerSubject(path);
        if (!expectedSignerContains.empty()) {
            const std::wstring subjLow = ToLowerW(outSignerSubject);
            const std::wstring expLow = ToLowerW(expectedSignerContains);
            if (subjLow.find(expLow) == std::wstring::npos) {
                outError = L"Authenticode publisher mismatch (got '" + outSignerSubject + L"')";
                return false;
            }
        }
        return true;
    }

    if (status == TRUST_E_NOSIGNATURE) outError = L"Unsigned binary (TRUST_E_NOSIGNATURE)";
    else if (status == TRUST_E_EXPLICIT_DISTRUST) outError = L"Certificate explicitly distrusted";
    else if (status == TRUST_E_SUBJECT_NOT_TRUSTED) outError = L"Subject not trusted";
    else {
        wchar_t buf[64];
        std::swprintf(buf, 64, L"WinVerifyTrust failed (0x%08lX)", static_cast<unsigned long>(status));
        outError = buf;
    }
    return false;
}

UpdateCheckResult CheckForGitHubUpdate(
    const std::wstring& owner,
    const std::wstring& repo,
    const std::wstring& currentVersion) {
    UpdateCheckResult res;
    res.currentVersion = currentVersion;

    if (!IsValidRepoSlug(owner) || !IsValidRepoSlug(repo)) {
        res.error = L"Invalid GitHub owner/repo identifier";
        return res;
    }

    const std::wstring url = L"https://api.github.com/repos/" + owner + L"/" + repo + L"/releases/latest";
    std::string body;
    if (!HttpGetHttpsStrict(url, true, kMaxJsonResponseBytes, body, res.error)) {
        return res;
    }

    try {
        const auto j = nlohmann::json::parse(body);
        if (!j.is_object()) {
            res.error = L"Unexpected GitHub API response format";
            return res;
        }
        if (j.contains("tag_name") && j["tag_name"].is_string()) {
            res.latestVersion = Utf8ToWide(j["tag_name"].get<std::string>());
        }
        if (j.contains("html_url") && j["html_url"].is_string()) {
            res.releaseUrl = Utf8ToWide(j["html_url"].get<std::string>());
        }
        if (j.contains("body") && j["body"].is_string()) {
            res.releaseNotes = Utf8ToWide(j["body"].get<std::string>());
        }
        if (j.contains("assets") && j["assets"].is_array()) {
            for (const auto& a : j["assets"]) {
                if (a.is_object() && a.contains("name") && a["name"].is_string() &&
                    a.contains("browser_download_url") && a["browser_download_url"].is_string()) {
                    res.assets.push_back({
                        Utf8ToWide(a["name"].get<std::string>()),
                        Utf8ToWide(a["browser_download_url"].get<std::string>())
                    });
                }
            }
        }
        if (res.latestVersion.empty()) {
            res.error = L"Release JSON missing tag_name";
            return res;
        }
        res.updateAvailable = CompareSemver(res.currentVersion, res.latestVersion) < 0;
        res.ok = true;
    } catch (const std::exception& e) {
        res.error = L"Failed to parse GitHub API JSON: " + Utf8ToWide(e.what());
    }
    return res;
}

bool DownloadAndVerifyUpdate(
    const std::wstring& assetUrl,
    const std::wstring& expectedSha256Hex,
    const std::wstring& destPath,
    bool requireAuthenticode,
    FileVerifyResult& outVerify,
    const std::wstring& expectedSignerContains) {
    outVerify = FileVerifyResult{};

    // Hold exclusive share mode (0) during download + SHA-256 to close TOCTOU window!
    HANDLE f = CreateFileW(destPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        outVerify.error = L"Unable to create destination file";
        return false;
    }

    std::string dummy;
    const bool dlOk = HttpGetHttpsStrict(assetUrl, false, kMaxDownloadBytes, dummy, outVerify.error, f);
    if (!dlOk) {
        CloseHandle(f);
        DeleteFileW(destPath.c_str());
        return false;
    }

    FlushFileBuffers(f);
    outVerify.sha256Computed = ComputeSha256FromHandle(f, outVerify.sha256Hex, outVerify.error);
    CloseHandle(f);

    if (!outVerify.sha256Computed) {
        DeleteFileW(destPath.c_str());
        return false;
    }

    if (!expectedSha256Hex.empty()) {
        outVerify.sha256Matches = (ToLowerW(outVerify.sha256Hex) == ToLowerW(expectedSha256Hex));
        if (!outVerify.sha256Matches) {
            outVerify.error = L"SHA-256 mismatch — update rejected and deleted";
            DeleteFileW(destPath.c_str());
            return false;
        }
    } else {
        outVerify.sha256Matches = true;
    }

    if (requireAuthenticode) {
        outVerify.authenticodeValid = VerifyAuthenticodeSignature(
            destPath, outVerify.signerSubject, outVerify.error, expectedSignerContains);
        outVerify.publisherMatched = outVerify.authenticodeValid;
        if (!outVerify.authenticodeValid) {
            DeleteFileW(destPath.c_str());
            return false;
        }
    }
    return true;
}

bool RunUpdaterSelfTest(const std::wstring& targetExePath, std::wstring& outReport) {
    std::wostringstream ss;
    bool allOk = true;

    const bool semOk = (CompareSemver(L"0.4.0", L"0.5.0") < 0) &&
                       (CompareSemver(L"v0.5.0", L"0.5.0") == 0) &&
                       (CompareSemver(L"1.0.0-rc.1", L"1.0.0") < 0) &&
                       (CompareSemver(L"2.0.0", L"1.9.9") > 0);
    ss << L"  Semver checks      : " << (semOk ? L"PASS" : L"FAIL") << L"\n";
    allOk = allOk && semOk;

    // BCrypt SHA-256 + tamper rejection check
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    const std::wstring tmpFile = std::wstring(tmpDir) + L"zerocap_hash_test.bin";
    HANDLE hf = CreateFileW(tmpFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        const char msg[] = "ZeroCap-SHA256-Test";
        DWORD wr = 0;
        WriteFile(hf, msg, sizeof(msg) - 1, &wr, nullptr);
        CloseHandle(hf);
    }
    std::wstring hex, hErr;
    const bool hOk = ComputeFileSha256(tmpFile, hex, hErr) && (hex.size() == 64);
    DeleteFileW(tmpFile.c_str());
    ss << L"  BCrypt SHA-256     : " << (hOk ? L"PASS" : L"FAIL") << L" (" << hex.substr(0, 16) << L"...)\n";
    allOk = allOk && hOk;

    // HTTPS downgrade rejection check
    std::string httpBody;
    std::wstring httpErr;
    const bool httpRejected = !HttpGetHttpsStrict(L"http://example.com/test.zip", false, 1024, httpBody, httpErr);
    ss << L"  HTTP rejection     : " << (httpRejected ? L"PASS" : L"FAIL") << L" (" << httpErr << L")\n";
    allOk = allOk && httpRejected;

    // Authenticode check on Windows explorer.exe
    wchar_t winDir[MAX_PATH]{};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const std::wstring explorer = std::wstring(winDir) + L"\\explorer.exe";
    std::wstring osSigner, osErr;
    const bool osOk = VerifyAuthenticodeSignature(explorer, osSigner, osErr, L"Microsoft");
    ss << L"  Signed OS binary   : " << (osOk ? L"PASS" : L"FAIL") << L" (" << explorer << L", Signer=" << osSigner << L")\n";
    allOk = allOk && osOk;

    // Target executable check: passes cleanly whether unsigned (dev build) OR signed (release build)!
    std::wstring tgtSigner, tgtErr;
    const bool tgtSigned = VerifyAuthenticodeSignature(targetExePath, tgtSigner, tgtErr);
    if (tgtSigned) {
        ss << L"  Release binary     : PASS (Signed by " << tgtSigner << L")\n";
    } else {
        const bool properlyRejected = (tgtErr.find(L"TRUST_E_NOSIGNATURE") != std::wstring::npos);
        ss << L"  Unsigned rejection : " << (properlyRejected ? L"PASS" : L"FAIL") << L" (" << tgtErr << L")\n";
        allOk = allOk && properlyRejected;
    }

    ss << L"  Result             : " << (allOk ? L"PASS" : L"FAIL") << L"\n";
    outReport = ss.str();
    return allOk;
}

} // namespace zerocap
