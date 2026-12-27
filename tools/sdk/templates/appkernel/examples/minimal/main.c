#include <appkernel.h>

#include <stdio.h>

static void print_version(const char* label, UINT32 version_be)
{
    printf(
        "%s %lu.%lu.%lu.%lu\n",
        label,
        (unsigned long)YUMEDISK_VERSION_MAJOR(version_be),
        (unsigned long)YUMEDISK_VERSION_MINOR(version_be),
        (unsigned long)YUMEDISK_VERSION_PATCH(version_be),
        (unsigned long)YUMEDISK_VERSION_BUILD(version_be));
}

int main(void)
{
    AK_COMPONENT_VERSIONS versions;
    AK_STATUS status;

    versions.AppKernelVersionBe = 0U;
    versions.KmdfVersionBe = 0U;
    versions.KmdfMaxDisks = 0U;

    print_version("SDK header AppKernel", YUMEDISK_COMPONENT_VERSION_BE);

    status = AkQueryComponentVersions(&versions);
    if (status != AK_STATUS_SUCCESS) {
        printf(
            "AkQueryComponentVersions failed: 0x%08lX "
            "(driver or AppKernel service not installed)\n",
            (unsigned long)status);
        return 0;
    }

    print_version("AppKernel", versions.AppKernelVersionBe);
    print_version("KMDF", versions.KmdfVersionBe);
    printf("KMDF max disks per session: %lu\n", (unsigned long)versions.KmdfMaxDisks);
    return 0;
}
