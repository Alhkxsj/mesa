#include <stdio.h>
#include <stddef.h>
#include "include/drm-uapi/mali_kbase_ioctl.h"

int main(void)
{
    printf("notification size = %zu\n",
           sizeof(struct base_csf_notification));
    printf("notification.type = %zu\n",
           offsetof(struct base_csf_notification, type));
    printf("notification.payload = %zu\n",
           offsetof(struct base_csf_notification, payload));
    printf("csg_error.handle = %zu\n",
           offsetof(struct base_csf_notification, payload.csg_error.handle));
    printf("csg_error.error = %zu\n",
           offsetof(struct base_csf_notification, payload.csg_error.error));
    printf("error_type = %zu\n",
           offsetof(struct base_gpu_queue_group_error, error_type));
    printf("fatal_group.sideband = %zu\n",
           offsetof(struct base_gpu_queue_group_error,
                    payload.fatal_group.sideband));
    printf("fatal_group.status = %zu\n",
           offsetof(struct base_gpu_queue_group_error,
                    payload.fatal_group.status));
    printf("fatal payload size = %zu\n",
           sizeof(struct base_gpu_queue_group_error_fatal_payload));
    return 0;
}
