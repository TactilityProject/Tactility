# app-hub-module

App Hub service (`tactility.apphub`): finds, installs and removes apps from the online app catalog.
The C API is in `<app_hub/app_hub.h>`.

- `app_hub_search()` lists the catalog apps that are compatible with the device, merged with all installed apps.
- `app_hub_refresh()`, `app_hub_install()`, `app_hub_update_all()` and `app_hub_remove()` queue an operation. Operations run one at a time
  on a background task, which stops after 5 seconds without operations and starts again for the next one.
- Subscribe with `app_hub_event_subscribe()`, then wait with `app_hub_event_await()` and read with `app_hub_event_poll()`.
  The events are `REFRESHING`/`REFRESHED`, `INSTALLING`/`INSTALLED`, `REMOVING`/`REMOVED` and `UPDATING`/`UPDATED`, with the app id and the result.

The `apphub` shell command uses the same API: `refresh`, `search [query]`, `updates`, `info <id>`, `install <id>`, `update`, `remove <id>` and `repo [list|add|remove|enable|disable] [url]`.

## Repositories

The catalog is made of repositories: servers with a catalog of apps, in the layout that [TactilityAppPublisher](https://github.com/TactilityProject/TactilityAppPublisher) publishes (`<base url>/<version>/list-<platform>-<page>.json`).
The official repository is always in the list. It can be disabled, but not removed. `app_hub_repository_add()`, `_remove()` and `_set_enabled()` change the list, which is stored in the service's user data directory.
A change queues a refresh.

- The base URL starts with `https://`. The official repository is verified with a pinned root certificate (`app_hub_configure_certificate()`), the others with the trusted root certificates of the platform.
- When more than one repository has an app, the app of the first repository in the list is used.
- A repository that can't be refreshed keeps its previous apps, and the other repositories are still refreshed. `AppHubRepository.refresh_error` has the reason, and the refresh reports the last error.
- Entries of a list that aren't valid are skipped, such as an entry with an id that a package can't have. A list that isn't valid JSON fails as a whole.

The catalog has a file per repository in the service's user data directory, named after a hash of its base URL. It is available offline after the first refresh.

License: [Apache v2.0](LICENSE-Apache-2.0.md)
