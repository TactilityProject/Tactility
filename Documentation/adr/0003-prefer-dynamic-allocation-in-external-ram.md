# 0003. Prefer dynamic allocation in external RAM

- Status: Accepted
- Date: 2026-12-01

## Context

Static and stack allocation are often preferred in embedded projects. Both live in internal RAM, which is scarce, especially on devices without PSRAM. Dynamic allocation can place data in PSRAM when it is available.

## Decision

State is allocated dynamically with a preference for external RAM:

- Use `memory_alloc_with_policy()` with `MEMORY_CAPABILITY_EXTERNAL` in `MemoryPolicy.desired`.
- In C++ use `tt::newObject<T>()` and `tt::deleteObject()` (`<tactility/Memory.hpp>`), which do the same.
- Without PSRAM the allocation falls back to internal RAM automatically. A capability in `MemoryPolicy.required` has no fallback, so the allocation fails without PSRAM.

Static state:

- No file-scope or function-local `static` variables for state of more than about 64 bytes, or that hold buffers or containers. Bundle the state in a `struct` and allocate it.
- With a lifecycle, allocate on start and free on stop. Without one, allocate once on first use and never free.
- Long-lived containers use the `tt::std` replacements (`vector`, `deque`, `map`, `string`), which prefer external RAM. Other types use `tt::OptExternalAllocator<T>`.
- Large buffers in functions with small stacks go on the heap.

Data that must stay in internal RAM is excluded: `const` data (flash), DMA buffers, interrupt handler data, code that runs with the flash cache off, and the stacks of tasks that do file operations (see [0017](0017-file-operations-on-a-temporary-task-with-internal-stack.md)).

## Consequences

- Internal RAM is kept free for what requires it, and devices with PSRAM make full use of it.
- Allocations can fail and must be checked for `nullptr`.
- Allocation and release must be managed explicitly instead of relying on scope.
- External RAM is slower than internal RAM.
