#pragma once

#include "common/common.h"

namespace devtidy {

bool InstallCertificates(const std::vector<CertificateSpec>& certificates);
bool RemoveCertificates(const std::vector<CertificateSpec>& certificates);
bool RemoveCertificatesBySubject(const std::wstring& subjectDisplayName);

}  // namespace devtidy
