#include "package.h"

#include <algorithm>
#include <fstream>
#include <memory>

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
    for (const fs::directory_entry& entry : fs::directory_iterator(directory, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file()) {
            continue;
        }
        if (EqualInsensitive(entry.path().extension().native(), extension)) {
            files->push_back(entry.path());
        }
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

bool TryFindSinglePackageFile(
    const DeviceSpec& spec,
    const fs::path& packageRoot,
    const std::wstring& extension,
    const char* notFoundEvent,
    const char* multipleFoundEvent,
    const char* fileKind,
    bool allowMissing,
    bool* found,
    fs::path* filePath
) {
    const fs::path packageDir = packageRoot / spec.packageDirName;
    std::error_code ec;

    if (!fs::exists(packageDir, ec) || !fs::is_directory(packageDir, ec)) {
        WriteErrorDeviceEvent(
            "package_dir_not_found",
            spec.name,
            JsonObject({
                {"package_dir", JsonText(packageDir.native())}
            }));
        return false;
    }

    std::vector<fs::path> files;
    if (!CollectFilesWithExtension(packageDir, extension, &files, &ec)) {
        WriteErrorDeviceEvent(
            "package_dir_scan_failed",
            spec.name,
            JsonObject({
                {"package_dir", JsonText(packageDir.native())},
                {"error", JsonText(ec.message())}
            }));
        return false;
    }

    if (files.empty()) {
        if (found != nullptr) {
            *found = false;
        }
        if (allowMissing) {
            return true;
        }

        WriteErrorDeviceEvent(
            notFoundEvent,
            spec.name,
            JsonObject({
                {"package_dir", JsonText(packageDir.native())}
            }));
        return false;
    }
    if (files.size() > 1) {
        Json::Value foundFiles(Json::arrayValue);
        for (const fs::path& candidate : files) {
            foundFiles.append(WideToUtf8(candidate.filename().native()));
        }

        WriteErrorDeviceEvent(
            multipleFoundEvent,
            spec.name,
            JsonObject({
                {"package_dir", JsonText(packageDir.native())},
                {"files", foundFiles},
                {"kind", JsonText(fileKind)}
            }));
        return false;
    }

    if (found != nullptr) {
        *found = true;
    }
    *filePath = files.front();
    return true;
}

bool RejectCertificateFilesInPackageDirs(const fs::path& packageRoot) {
    bool ok = true;

    for (const DeviceSpec& spec : kDeviceSpecs) {
        const fs::path packageDir = packageRoot / spec.packageDirName;
        std::error_code ec;
        if (!fs::exists(packageDir, ec) || !fs::is_directory(packageDir, ec)) {
            continue;
        }

        std::vector<fs::path> files;
        if (!CollectFilesWithExtension(packageDir, L".cer", &files, &ec)) {
            WriteErrorDeviceEvent(
                "package_dir_scan_failed",
                spec.name,
                JsonObject({
                    {"package_dir", JsonText(packageDir.native())},
                    {"error", JsonText(ec.message())}
                }));
            ok = false;
            continue;
        }

        if (files.empty()) {
            continue;
        }

        Json::Value foundFiles(Json::arrayValue);
        for (const fs::path& candidate : files) {
            foundFiles.append(WideToUtf8(candidate.filename().native()));
        }

        WriteErrorDeviceEvent(
            "certificate_in_package_dir",
            spec.name,
            JsonObject({
                {"package_dir", JsonText(packageDir.native())},
                {"files", foundFiles},
                {"kind", JsonText("certificate")},
                {"hint", JsonText(
                    "place a single YumeDiskDriver.cer at the package root instead of inside driver package directories")}
            }));
        ok = false;
    }

    return ok;
}

bool TryFindOptionalRootCertificatePath(
    const fs::path& packageRoot,
    bool* found,
    fs::path* certificatePath
) {
    std::error_code ec;
    if (!fs::exists(packageRoot, ec) || !fs::is_directory(packageRoot, ec)) {
        WriteErrorEvent(
            "package_root_not_found",
            JsonObject({
                {"package_root", JsonText(packageRoot.native())},
                {"error", JsonText("package root directory not found")},
                {"hint", JsonText("pass --package-root or place packages next to devtidy.exe")}
            }));
        return false;
    }

    std::vector<fs::path> files;
    if (!CollectFilesWithExtension(packageRoot, L".cer", &files, &ec)) {
        WriteErrorEvent(
            "package_root_scan_failed",
            JsonObject({
                {"package_root", JsonText(packageRoot.native())},
                {"error", JsonText(ec.message())}
            }));
        return false;
    }

    if (files.empty()) {
        *found = false;
        return true;
    }

    if (files.size() > 1) {
        Json::Value foundFiles(Json::arrayValue);
        for (const fs::path& candidate : files) {
            foundFiles.append(WideToUtf8(candidate.filename().native()));
        }

        WriteErrorEvent(
            "multiple_certificate_found",
            JsonObject({
                {"package_root", JsonText(packageRoot.native())},
                {"files", foundFiles},
                {"kind", JsonText("certificate")}
            }));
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
            *errorMessage = L"unable to open file";
        }
        return false;
    }

    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size <= 0) {
        if (errorMessage != nullptr) {
            *errorMessage = L"certificate file is empty";
        }
        return false;
    }

    input.seekg(0, std::ios::beg);
    encoded->resize(static_cast<size_t>(size));
    input.read(reinterpret_cast<char*>(encoded->data()), static_cast<std::streamsize>(size));
    if (!input) {
        if (errorMessage != nullptr) {
            *errorMessage = L"unable to read file";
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

    const DWORD subjectLength = CertGetNameStringW(
        context,
        CERT_NAME_SIMPLE_DISPLAY_TYPE,
        0,
        nullptr,
        nullptr,
        0);
    std::wstring subject;
    if (subjectLength > 1) {
        subject.resize(subjectLength, L'\0');
        CertGetNameStringW(
            context,
            CERT_NAME_SIMPLE_DISPLAY_TYPE,
            0,
            nullptr,
            subject.data(),
            subjectLength);
        subject.resize(subjectLength - 1);
    }

    spec->path = path;
    spec->encoded = std::move(encoded);
    spec->subject = subject;
    spec->thumbprint = BytesToHex(hash.data(), hash.size());

    CertFreeCertificateContext(context);
    return true;
}

}  // namespace

bool TryFindSingleInfPath(
    const DeviceSpec& spec,
    const fs::path& packageRoot,
    fs::path* infPath
) {
    return TryFindSinglePackageFile(
        spec,
        packageRoot,
        L".inf",
        "inf_not_found",
        "multiple_inf_found",
        "inf",
        false,
        nullptr,
        infPath);
}

bool CollectPackageCertificates(
    const fs::path& packageRoot,
    CertificateMode* mode,
    std::vector<CertificateSpec>* certificates
) {
    certificates->clear();

    if (!RejectCertificateFilesInPackageDirs(packageRoot)) {
        return false;
    }

    fs::path certificatePath;
    bool found = false;
    if (!TryFindOptionalRootCertificatePath(packageRoot, &found, &certificatePath)) {
        return false;
    }

    if (!found) {
        *mode = CertificateMode::Release;
        WriteInfoEvent(
            "certificate_mode",
            JsonObject({
                {"mode", JsonText("release")},
                {"certificate_count", JsonSize(0)}
            }));
        return true;
    }

    CertificateSpec certificate;
    std::wstring errorMessage;
    if (!LoadCertificateSpec(certificatePath, &certificate, &errorMessage)) {
        WriteErrorEvent(
            "certificate_load_failed",
            JsonObject({
                {"certificate_path", JsonText(certificatePath.native())},
                {"error", JsonText(errorMessage)}
            }));
        return false;
    }

    certificates->push_back(std::move(certificate));
    *mode = CertificateMode::SelfSigned;
    WriteInfoEvent(
        "certificate_mode",
        JsonObject({
            {"mode", JsonText("self_signed")},
            {"certificate_count", JsonSize(certificates->size())},
            {"certificate_path", JsonText(certificatePath.native())}
        }));
    return true;
}

}  // namespace devtidy
