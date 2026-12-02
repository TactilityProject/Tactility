# 0005. C API for the kernel, apps and services

- Status: Accepted
- Date: 2026-12-01

## Context

Apps and modules, including external ones loaded as ELF files, link against the kernel. A C++ class interface would expose them to C++ ABI details.

## Decision

The kernel, apps and services expose a C API:

- Apps have an `AppManifest` and a `main(argc, argv)` entry point.
- Services have a `ServiceManifest` with create, destroy, start and stop callbacks.
- Kernel headers are pure C. Implementations may be C++, which is preferred for drivers, behind those headers.

## Consequences

- A stable C ABI that external apps can link against.
- Less type safety and convenience than C++ classes at the API boundary.
- Header and implementation naming follow two conventions, see the coding style rules.
