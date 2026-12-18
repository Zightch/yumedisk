#include "package/package.h"

#include <algorithm>
#include <fstream>

#include <wincrypt.h>

namespace devtidy {

namespace {

bool CollectFilesWithExtension(
    const fs::path& directory,
    const std::wstring& extension,
    std::vector<fs::path>* files,
    std::error_code* errorCode
) {
    files->clear();
    std::error_code ec;
    fs::directory_iterator iterator(directory, ec);
    const fs::directory_iterator end;
    while (!ec && iterator != end) {
        const fs::directory_entry& entry = *iterator;
        const bool isRegularFile = entry.is_regular_file(ec);
        if (ec) {
            break;
        }
        if (isRegularFile && EqualInsensitive(entry.path().extension().native(), extension)) {
            files->push_back(entry.path());
        }
        iterator.increment(ec);
    }

    if (ec) {
        if (errorCode != nullptr) {
            *errorCode = ec;
        }
        return false;
    }

    std::sort(files->begin(), files->end());
    return true;
}

std::wstring JoinFileNames(const std::vector<fs::path>& files) {
    std::wstring joined;
    for (size_t index = 0; index < files.size(); ++index) {
        if (index != 0) {
            joined += L", ";
        }
        joined += files[index].filename().native();
    }
    return joined;
}

bool TryFindOptionalRootCertificatePath(
    const fs::path& packageRoot,
    bool* found,
    fs::path* certificatePath
) {
    std::error_code ec;
    if (!fs::exists(packageRoot, ec) || !fs::is_directory(packageRoot, ec)) {
        LogError(
            L"未找到驱动包根目录：" + packageRoot.native() +
            L"。请传入 --package-root，或把驱动包放在程序同目录。");
        return false;
    }

    std::vector<fs::path> files;
    if (!CollectFilesWithExtension(packageRoot, L".cer", &files, &ec)) {
        LogError(
            L"扫描驱动包根目录失败：" + packageRoot.native() + L" — " +
            AnsiToWide(ec.message()));
        return false;
    }

    if (files.empty()) {
        *found = false;
        return true;
    }

    if (files.size() > 1) {
        LogError(
            L"驱动包根目录存在多个证书文件，请只保留一个：" + packageRoot.native() + L" → " +
            JoinFileNames(files));
        return false;
    }

    *found = true;
    *certificatePath = files.front();
    return true;
}

bool ReadFileBinary(
    const fs::path& path,
    std::vector<BYTE>* encoded,
    std::wstring* errorMessage
) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (errorMessage != nullptr) {
            *errorMessage = L"无法打开文件";
        }
        return false;
    }

    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size <= 0) {
        if (errorMessage != nullptr) {
            *errorMessage = L"证书文件为空";
        }
        return false;
    }

    input.seekg(0, std::ios::beg);
    encoded->resize(static_cast<size_t>(size));
    input.read(reinterpret_cast<char*>(encoded->data()), static_cast<std::streamsize>(size));
    if (!input) {
        if (errorMessage != nullptr) {
            *errorMessage = L"无法读取文件";
        }
        return false;
    }

    return true;
}

bool LoadCertificateSpec(
    const fs::path& path,
    CertificateSpec* spec,
    std::wstring* errorMessage
) {
    std::vector<BYTE> encoded;
    if (!ReadFileBinary(path, &encoded, errorMessage)) {
        return false;
    }

    PCCERT_CONTEXT context = CertCreateCertificateContext(
        X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
        encoded.data(),
        static_cast<DWORD>(encoded.size()));
    if (context == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        return false;
    }

    DWORD hashSize = 0;
    if (!CertGetCertificateContextProperty(context, CERT_HASH_PROP_ID, nullptr, &hashSize) ||
        hashSize == 0) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        CertFreeCertificateContext(context);
        return false;
    }

    std::vector<BYTE> hash(hashSize);
    if (!CertGetCertificateContextProperty(context, CERT_HASH_PROP_ID, hash.data(), &hashSize)) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        CertFreeCertificateContext(context);
        return false;
    }

    spec->encoded = std::move(encoded);
    spec->hash = std::move(hash);

    CertFreeCertificateContext(context);
    return true;
}

}  // namespace

bool LoadPackageCertificate(const fs::path& packageRoot, CertificateSpec* certificate) {
    *certificate = {};
    fs::path certificatePath;
    bool found = false;
    if (!TryFindOptionalRootCertificatePath(packageRoot, &found, &certificatePath)) {
        return false;
    }

    if (!found) {
        LogInfo(L"证书模式：正式签名（无需安装证书）");
        return true;
    }

    std::wstring errorMessage;
    if (!LoadCertificateSpec(certificatePath, certificate, &errorMessage)) {
        LogError(L"加载证书失败：" + certificatePath.native() + L" — " + errorMessage);
        return false;
    }

    LogInfo(L"证书模式：自签名（" + certificatePath.native() + L"）");
    return true;
}

}  // namespace devtidy
