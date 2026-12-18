#pragma once

#include "common/common.h"

namespace devtidy {

bool LoadPackageCertificate(const fs::path& packageRoot, CertificateSpec* certificate);

}  // namespace devtidy
