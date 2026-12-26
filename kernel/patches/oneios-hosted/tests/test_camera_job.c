/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <string.h>

#include "restore_camera.c"

int main(void)
{
    const char camera[] = "com.apple.cameracaptured";
    char labels[128] = "com.apple.analyticsd";
    assert(oneios_jobs_restore_camera(labels, sizeof(labels), "", ""));
    assert(!strcmp(labels, "com.apple.analyticsd,com.apple.cameracaptured"));
    assert(!oneios_jobs_restore_camera(labels, sizeof(labels), "", ""));
    strcpy(labels, "com.apple.analyticsd,");
    assert(!oneios_jobs_restore_camera(labels, sizeof(labels), camera, ""));
    assert(!oneios_jobs_restore_camera(labels, sizeof(labels), "", camera));
    assert(!oneios_jobs_restore_camera(labels, strlen(labels) + sizeof(camera) - 1, "", ""));
    assert(!strcmp(labels, "com.apple.analyticsd,"));
    assert(oneios_jobs_restore_camera(labels, strlen(labels) + sizeof(camera), "com.apple.cameracaptured.foo", ""));
    assert(!strcmp(labels, "com.apple.analyticsd,com.apple.cameracaptured"));
    strcpy(labels, "-");
    assert(!oneios_jobs_restore_camera(labels, sizeof(labels), "", ""));
    labels[0] = 0;
    assert(!oneios_jobs_restore_camera(labels, sizeof(labels), "", ""));
    return 0;
}
