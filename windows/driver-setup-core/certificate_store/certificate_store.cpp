#include "certificate_store/certificate_store.h"

#include <memory>

#include <wincrypt.h>

namespace devtidy {

namespace {

std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)>
CreateCertificateContext(const CertificateSpec& spec) {
    PCCERT_CONTEXT context = CertCreateCertificateContext(
        X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
        spec.encoded.data(),
        static_cast<DWORD>(spec.encoded.size()));
    return std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)>(
        context,
        CertFreeCertificateContext);
}

HCERTSTORE OpenLocalMachineStore(const wchar_t* storeName) {
    return CertOpenStore(
        CERT_STORE_PROV_SYSTEM_W,
        0,
        0,
        CERT_SYSTEM_STORE_LOCAL_MACHINE,
        storeName);
}

bool StoreContainsCertificate(HCERTSTORE store, PCCERT_CONTEXT certificate) {
    PCCERT_CONTEXT existing = CertFindCertificateInStore(
        store,
        X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
        0,
        CERT_FIND_EXISTING,
        certificate,
        nullptr);
    if (existing != nullptr) {
        CertFreeCertificateContext(existing);
        return true;
    }

    return false;
}

bool EnsureCertificateInStore(
    const CertificateSpec& spec,
    const wchar_t* storeName,
    bool* added,
    std::wstring* errorMessage
) {
    std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)> context =
        CreateCertificateContext(spec);
    if (!context) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        return false;
    }

    HCERTSTORE store = OpenLocalMachineStore(storeName);
    if (store == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        return false;
    }

    const bool alreadyPresent = StoreContainsCertificate(store, context.get());
    if (!alreadyPresent) {
        if (!CertAddCertificateContextToStore(
                store,
                context.get(),
                CERT_STORE_ADD_REPLACE_EXISTING,
                nullptr)) {
            if (errorMessage != nullptr) {
                *errorMessage = GetLastErrorMessage(GetLastError());
            }
            CertCloseStore(store, 0);
            return false;
        }
    }

    if (added != nullptr) {
        *added = !alreadyPresent;
    }

    CertCloseStore(store, 0);
    return true;
}

bool RemoveCertificateFromStore(
    const CertificateSpec& spec,
    const wchar_t* storeName,
    bool* removed,
    std::wstring* errorMessage
) {
    std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)> context =
        CreateCertificateContext(spec);
    if (!context) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        return false;
    }

    HCERTSTORE store = OpenLocalMachineStore(storeName);
    if (store == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        return false;
    }

    bool anyRemoved = false;
    for (;;) {
        PCCERT_CONTEXT existing = CertFindCertificateInStore(
            store,
            X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
            0,
            CERT_FIND_EXISTING,
            context.get(),
            nullptr);
        if (existing == nullptr) {
            break;
        }

        if (!CertDeleteCertificateFromStore(existing)) {
            if (errorMessage != nullptr) {
                *errorMessage = GetLastErrorMessage(GetLastError());
            }
            CertCloseStore(store, 0);
            return false;
        }

        anyRemoved = true;
    }

    if (removed != nullptr) {
        *removed = anyRemoved;
    }

    CertCloseStore(store, 0);
    return true;
}

std::wstring GetCertificateDisplayName(PCCERT_CONTEXT context) {
    const DWORD subjectLength = CertGetNameStringW(
        context,
        CERT_NAME_SIMPLE_DISPLAY_TYPE,
        0,
        nullptr,
        nullptr,
        0);
    if (subjectLength <= 1) {
        return {};
    }

    std::wstring subject(subjectLength, L'\0');
    CertGetNameStringW(
        context,
        CERT_NAME_SIMPLE_DISPLAY_TYPE,
        0,
        nullptr,
        subject.data(),
        subjectLength);
    subject.resize(subjectLength - 1);
    return subject;
}

bool RemoveCertificatesBySubjectFromStore(
    const std::wstring& subjectDisplayName,
    const wchar_t* storeName,
    size_t* removedCount,
    std::wstring* errorMessage
) {
    HCERTSTORE store = OpenLocalMachineStore(storeName);
    if (store == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        return false;
    }

    size_t removed = 0;
    PCCERT_CONTEXT current = nullptr;
    while ((current = CertEnumCertificatesInStore(store, current)) != nullptr) {
        const std::wstring displayName = GetCertificateDisplayName(current);
        if (!EqualInsensitive(displayName, subjectDisplayName)) {
            continue;
        }

        PCCERT_CONTEXT toDelete = CertDuplicateCertificateContext(current);
        if (toDelete == nullptr) {
            if (errorMessage != nullptr) {
                *errorMessage = GetLastErrorMessage(GetLastError());
            }
            CertFreeCertificateContext(current);
            CertCloseStore(store, 0);
            return false;
        }

        if (!CertDeleteCertificateFromStore(toDelete)) {
            if (errorMessage != nullptr) {
                *errorMessage = GetLastErrorMessage(GetLastError());
            }
            CertFreeCertificateContext(current);
            CertCloseStore(store, 0);
            return false;
        }

        ++removed;
    }

    if (removedCount != nullptr) {
        *removedCount = removed;
    }

    CertCloseStore(store, 0);
    return true;
}

}  // namespace

bool InstallCertificates(const std::vector<CertificateSpec>& certificates) {
    bool ok = true;

    for (const CertificateSpec& certificate : certificates) {
        bool rootAdded = false;
        bool publisherAdded = false;
        std::wstring rootError;
        std::wstring publisherError;

        if (!EnsureCertificateInStore(certificate, L"ROOT", &rootAdded, &rootError)) {
            LogError(
                L"安装证书失败（Root）：" + certificate.subject + L" — " + rootError);
            ok = false;
            continue;
        }

        if (!EnsureCertificateInStore(
                certificate,
                L"TrustedPublisher",
                &publisherAdded,
                &publisherError)) {
            LogError(
                L"安装证书失败（TrustedPublisher）：" + certificate.subject + L" — " +
                publisherError);
            ok = false;
            continue;
        }

        if (rootAdded || publisherAdded) {
            LogInfo(L"已安装证书：" + certificate.subject + L"（" + certificate.thumbprint + L"）");
        } else {
            LogInfo(L"证书已存在：" + certificate.subject + L"（" + certificate.thumbprint + L"）");
        }
    }

    return ok;
}

bool RemoveCertificates(const std::vector<CertificateSpec>& certificates) {
    bool ok = true;

    for (const CertificateSpec& certificate : certificates) {
        bool rootRemoved = false;
        bool publisherRemoved = false;
        std::wstring rootError;
        std::wstring publisherError;

        if (!RemoveCertificateFromStore(certificate, L"ROOT", &rootRemoved, &rootError)) {
            LogError(
                L"移除证书失败（Root）：" + certificate.subject + L" — " + rootError);
            ok = false;
        }

        if (!RemoveCertificateFromStore(
                certificate,
                L"TrustedPublisher",
                &publisherRemoved,
                &publisherError)) {
            LogError(
                L"移除证书失败（TrustedPublisher）：" + certificate.subject + L" — " +
                publisherError);
            ok = false;
        }

        if (!rootRemoved && !publisherRemoved) {
            LogInfo(L"证书不存在（已跳过）：" + certificate.subject);
        } else {
            LogInfo(L"已移除证书：" + certificate.subject + L"（" + certificate.thumbprint + L"）");
        }
    }

    return ok;
}

bool RemoveCertificatesBySubject(const std::wstring& subjectDisplayName) {
    size_t rootRemoved = 0;
    size_t publisherRemoved = 0;
    std::wstring rootError;
    std::wstring publisherError;
    bool ok = true;

    if (!RemoveCertificatesBySubjectFromStore(
            subjectDisplayName,
            L"ROOT",
            &rootRemoved,
            &rootError)) {
        LogError(L"按主题移除证书失败（Root）：" + subjectDisplayName + L" — " + rootError);
        ok = false;
    }

    if (!RemoveCertificatesBySubjectFromStore(
            subjectDisplayName,
            L"TrustedPublisher",
            &publisherRemoved,
            &publisherError)) {
        LogError(
            L"按主题移除证书失败（TrustedPublisher）：" + subjectDisplayName + L" — " +
            publisherError);
        ok = false;
    }

    if (!ok) {
        return false;
    }

    if (rootRemoved == 0 && publisherRemoved == 0) {
        LogInfo(L"未找到主题为“" + subjectDisplayName + L"”的证书（已跳过）");
    } else {
        LogInfo(
            L"已按主题移除证书：“" + subjectDisplayName + L"”（Root " +
            std::to_wstring(rootRemoved) + L" 份，TrustedPublisher " +
            std::to_wstring(publisherRemoved) + L" 份）");
    }

    return true;
}

}  // namespace devtidy
