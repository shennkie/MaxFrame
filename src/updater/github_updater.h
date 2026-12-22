#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace zerocap {

#ifndef ZEROCAP_VERSION_WIDE
#define ZEROCAP_VERSION_WIDE L"0.6.0"
#endif

constexpr const wchar_t* kZeroCapVersion = ZEROCAP_VERSION_WIDE;

struct ReleaseAssetInfo {
    std::wstring name;
    std::wstring downloadUrl;
};

struct UpdateCheckResult {
    bool ok = false;
    bool updateAvailable = false;
    std::wstring currentVersion;
    std::wstring latestVersion;
    std::wstring releaseUrl;
    std::wstring releaseNotes;
    std::vector<ReleaseAssetInfo> assets;
    std::wstring error;
};

struct FileVerifyResult {
    bool sha256Computed = false;
    bool sha256Matches = false;
    bool authenticodeValid = false;
    bool publisherMatched = false;
    std::wstring sha256Hex;
    std::wstring signerSubject;
    std::wstring error;
};

// Compares two semver strings including optional pre-release tags (1.0.0-rc.1 < 1.0.0).
int CompareSemver(const std::wstring& a, const std::wstring& b);

// Streams a file through Windows BCrypt SHA-256 and returns lowercase 64-char hex.
bool ComputeFileSha256(const std::wstring& path, std::wstring& outHex, std::wstring& outError);

// Validates Authenticode signature via WinVerifyTrust (WTD_REVOKE_WHOLECHAIN, online CRL/OCSP)
// and optionally pins expected signer substring (case-insensitive).
bool VerifyAuthenticodeSignature(
    const std::wstring& path,
    std::wstring& outSignerSubject,
    std::wstring& outError,
    const std::wstring& expectedSignerContains = L"");

// Queries GitHub Releases API over HTTPS TLS 1.2/1.3 (manual/opt-in only; zero telemetry).
UpdateCheckResult CheckForGitHubUpdate(
    const std::wstring& owner,
    const std::wstring& repo,
    const std::wstring& currentVersion = kZeroCapVersion);

// Downloads an update asset over HTTPS ONLY (blocks HTTPS->HTTP downgrade), enforces exact
// SHA-256 match and optional Authenticode publisher pin, deleting immediately on mismatch.
bool DownloadAndVerifyUpdate(
    const std::wstring& assetUrl,
    const std::wstring& expectedSha256Hex,
    const std::wstring& destPath,
    bool requireAuthenticode,
    FileVerifyResult& outVerify,
    const std::wstring& expectedSignerContains = L"");

// Runs cryptographic self-tests (semver incl. prerelease, BCrypt SHA-256 + tamper reject,
// Authenticode check on OS binary, and non-fragile check on target exe).
bool RunUpdaterSelfTest(const std::wstring& targetExePath, std::wstring& outReport);

} // namespace zerocap
