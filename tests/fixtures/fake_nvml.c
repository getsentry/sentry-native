#include <stdio.h>

int
nvmlInit_v2(void)
{
    return 0;
}

int
nvmlShutdown(void)
{
    return 0;
}

int
nvmlSystemGetDriverVersion(char *buf, unsigned len)
{
    snprintf(buf, len, "620.70.10");
    return 0;
}

int
nvmlDeviceGetCount_v2(unsigned *count)
{
    *count = 2;
    return 0;
}

int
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

int
nvmlDeviceGetHandleByUUID(const char *uuid, void **device)
{
    (void)uuid;
    return nvmlDeviceGetHandleByIndex_v2(1, device);
}

int
nvmlDeviceGetName(void *device, char *buf, unsigned len)
{
    (void)device;
    snprintf(buf, len, "NVIDIA GeForce RTX 3080");
    return 0;
}

int
nvmlDeviceGetUUID(void *device, char *buf, unsigned len)
{
    snprintf(
        buf, len, "GPU-f029aded-dfea-15a0-de0e-2612d984534%c", *(char *)device);
    return 0;
}
