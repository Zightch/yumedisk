#pragma once

#include "common/common.h"

namespace devtidy {

struct CertificateChanges {
    std::vector<const wchar_t*> stores;
    std::vector<BYTE> hash;
};

bool InstallCertificates(const CertificateSpec& certificate, CertificateChanges* changes);
void RollbackCertificates(const CertificateChanges& changes);
bool ReadInstalledCertificate(const fs::path& root, CertificateSpec* certificate);
bool SaveTrust(const fs::path& dir, const CertificateSpec& certificate);
bool RestoreTrust(const fs::path& dir);
bool RemoveInstalledCertificates(const fs::path& root);

}  // namespace devtidy
