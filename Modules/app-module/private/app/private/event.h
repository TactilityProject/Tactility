#pragma once

#include <app/event.h>
#include <app/instance.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Deliver @a event to every subscription registered for @a app_instance_id (normally exactly one).
 * @warning Does not work in ISR context.
 * @retval ERROR_NONE delivered to at least one subscription
 * @retval ERROR_NOT_FOUND no subscription is registered for @a app_instance_id
 * @retval ERROR_RESOURCE at least one matching subscription's queue was full and the event was
 * dropped for that subscription, because it's a signal or there is no memory to keep it
 * (still delivered to any other matching subscription)
 */
error_t app_event_emit(AppInstanceId app_instance_id, const struct AppEvent* event);

/**
 * Removes the subscriptions of an app that ended, without using them or their event group, as their memory can be gone already.
 * @return the number of subscriptions that were removed
 */
size_t app_event_remove_all(AppInstanceId app_instance_id);

#ifdef __cplusplus
}
#endif
