#ifdef _WIN32
#    define _CRT_SECURE_NO_WARNINGS
#    define NVML_EXPORT __declspec(dllexport)
#else
#    define NVML_EXPORT
#endif

#include <stdio.h>
#include <stdlib.h>

NVML_EXPORT int
nvmlInit_v2(void)
{
    if (getenv("SENTRY_TEST_FAKE_NVML_FAIL")) {
        return 1;
    }
    return 0;
}

NVML_EXPORT int
nvmlShutdown(void)
{
    return 0;
}

NVML_EXPORT int
nvmlSystemGetDriverVersion(char *buf, unsigned len)
{
    snprintf(buf, len, "620.70.10");
    return 0;
}

NVML_EXPORT int
nvmlDeviceGetCount_v2(unsigned *count)
{
    *count = 2;
    return 0;
}

NVML_EXPORT int
nvmlDeviceGetHandleByIndex_v2(unsigned index, void **device)
{
    static char devices[2];
    if (index >= 2) {
        return 2;
    }
    *device = &devices[index];
    devices[index] = (char)('0' + index);
    return 0;
}

NVML_EXPORT int
nvmlDeviceGetHandleByUUID(const char *uuid, void **device)
{
    (void)uuid;
    return nvmlDeviceGetHandleByIndex_v2(1, device);
}

NVML_EXPORT int
nvmlDeviceGetName(void *device, char *buf, unsigned len)
{
    (void)device;
    snprintf(buf, len, "NVIDIA GeForce RTX 3080");
    return 0;
}

NVML_EXPORT int
nvmlDeviceGetUUID(void *device, char *buf, unsigned len)
{
    snprintf(
        buf, len, "GPU-f029aded-dfea-15a0-de0e-2612d984534%c", *(char *)device);
    return 0;
}
