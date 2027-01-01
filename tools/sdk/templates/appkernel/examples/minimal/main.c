#include <appkernel.h>
#include <stdio.h>

static void report(const char* component, UINT32 version)
{
    printf("%-10s %lu.%lu.%lu.%lu\n", component,
           YUMEDISK_VERSION_MAJOR(version), YUMEDISK_VERSION_MINOR(version),
           YUMEDISK_VERSION_PATCH(version), YUMEDISK_VERSION_BUILD(version));
}

int main(void)
{
    AK_COMPONENT_VERSIONS versions = {0};
    AK_STATUS status = AkQueryComponentVersions(&versions);
    report("SDK", AK_VERSION_BE);
    if (status != AK_STATUS_SUCCESS) {
        fprintf(stderr, "AkQueryComponentVersions: 0x%08lX\n", (unsigned long)status);
        return 1;
    }
    report("AppKernel", versions.AppKernelVersionBe);
    report("KMDF", versions.KmdfVersionBe);
    if (versions.AppKernelVersionBe != AK_VERSION_BE || versions.KmdfVersionBe != AK_VERSION_BE) {
        fputs("Install matching SDK, AppKernel and KMDF versions.\n", stderr);
        return 2;
    }
    printf("Disk limit: %lu\n", (unsigned long)versions.KmdfMaxDisks);
    return 0;
}
