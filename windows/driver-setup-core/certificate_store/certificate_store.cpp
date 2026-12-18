#include "certificate_store/certificate_store.h"
#include "package/package.h"

#include <wincrypt.h>
#include <fstream>

namespace devtidy {
namespace {

constexpr const wchar_t* kStores[] = {L"ROOT", L"TrustedPublisher"};
// 旧版未记录安装状态，源目录缺失时仅认已发布的 YumeDiskDriver.cer，绝不按主题删除。
const std::vector<BYTE> kLegacyHash = {
    0xfd, 0x9b, 0xd4, 0x4a, 0x4e, 0x81, 0x8f, 0xd6, 0xaf, 0x52,
    0xa4, 0xb2, 0xa9, 0xde, 0x5f, 0x56, 0xde, 0xc7, 0x7f, 0x14
};

bool UpdateStore(const wchar_t* name, const std::vector<BYTE>& hash,
                 const CertificateSpec* install, bool* added = nullptr,
                 std::vector<BYTE>* snapshot = nullptr) {
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
        CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG, name);
    if (!store) {
        LogErrorDevice(name, L"打开证书库失败：" + GetLastErrorMessage(GetLastError()));
        return false;
    }
    CRYPT_HASH_BLOB key{static_cast<DWORD>(hash.size()), const_cast<BYTE*>(hash.data())};
    PCCERT_CONTEXT existing = CertFindCertificateInStore(store, X509_ASN_ENCODING,
        0, CERT_FIND_SHA1_HASH, &key, nullptr);
    bool ok = true;
    if (snapshot && existing) {
        snapshot->assign(existing->pbCertEncoded, existing->pbCertEncoded + existing->cbCertEncoded);
        CertFreeCertificateContext(existing);
    } else if (existing) {
        if (install) {
            CertFreeCertificateContext(existing);
        } else {
            ok = CertDeleteCertificateFromStore(existing);
        }
    } else if (GetLastError() != static_cast<DWORD>(CRYPT_E_NOT_FOUND)) {
        ok = false;
    } else if (install && !snapshot) {
        ok = CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, install->encoded.data(),
            static_cast<DWORD>(install->encoded.size()), CERT_STORE_ADD_NEW, nullptr);
        *added = ok;
    }
    if (!ok) {
        LogErrorDevice(name, L"更新证书失败：" + GetLastErrorMessage(GetLastError()));
    }
    CertCloseStore(store, 0);
    return ok;
}

}  // namespace

void RollbackCertificates(const CertificateChanges& changes) {
    for (const auto* name : changes.stores) {
        UpdateStore(name, changes.hash, nullptr);
    }
}

bool InstallCertificates(const CertificateSpec& certificate, CertificateChanges* changes) {
    if (certificate.encoded.empty()) {
        return true;
    }
    changes->hash = certificate.hash;
    for (const auto* name : kStores) {
        bool added = false;
        if (!UpdateStore(name, certificate.hash, &certificate, &added)) {
            RollbackCertificates(*changes);
            return false;
        }
        if (added) {
            changes->stores.push_back(name);
        }
    }
    return true;
}

bool ReadInstalledCertificate(const fs::path& root, CertificateSpec* certificate) {
    std::error_code ec;
    if (!root.empty() && fs::is_directory(root, ec) &&
        !LoadPackageCertificate(root, certificate)) {
        return false;
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
        LogError(L"无法确认驱动包目录：" + root.native());
        return false;
    }
    if (certificate->hash.empty()) {
        certificate->hash = kLegacyHash;
    }
    return true;
}

// Save each store independently: a publisher can already be trusted in just one.
bool SaveTrust(const fs::path& dir, const CertificateSpec& certificate) {
    fs::create_directory(dir);
    for (const auto* name : kStores) {
        std::vector<BYTE> encoded;
        if (!UpdateStore(name, certificate.hash, nullptr, nullptr, &encoded)) {
            return false;
        }
        std::ofstream out(dir / name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(certificate.hash.data()), certificate.hash.size());
        if (!encoded.empty()) {
            out.write(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        }
        out.close();
        if (!out) {
            return false;
        }
    }
    return true;
}

bool RestoreTrust(const fs::path& dir) {
    bool ok = true;
    for (const auto* name : kStores) {
        CertificateSpec cert;
        cert.hash.resize(kLegacyHash.size());
        std::ifstream in(dir / name, std::ios::binary);
        if (!in.read(reinterpret_cast<char*>(cert.hash.data()), cert.hash.size())) {
            return false;
        }
        cert.encoded.assign(std::istreambuf_iterator<char>(in), {});
        bool added = false;
        ok = UpdateStore(name, cert.hash, cert.encoded.empty() ? nullptr : &cert, &added) && ok;
    }
    return ok;
}

bool RemoveInstalledCertificates(const fs::path& root) {
    CertificateSpec certificate;
    if (!ReadInstalledCertificate(root, &certificate)) {
        return false;
    }
    const auto& hash = certificate.hash;
    bool ok = true;
    for (const auto* name : kStores) {
        ok = UpdateStore(name, hash, nullptr) && ok;
    }
    return ok;
}

}  // namespace devtidy
