# 0017. File operations on a temporary task with a stack in internal RAM

- Status: Accepted
- Date: 2026-12-01

## Context

On ESP32, file operations can access the flash, which disables the flash cache. External RAM is accessed through that cache, so it can't be used meanwhile. A task with its stack in external RAM crashes when it does file operations.

Internal RAM is scarce, so tasks prefer a stack in external RAM (see [0003](0003-prefer-dynamic-allocation-in-external-ram.md)). A task that keeps a stack in internal RAM only for occasional file operations wastes that memory for its whole lifetime.

## Decision

- Tasks prefer a stack in external RAM.
- File operations run on the `file_ops` task (`<tactility/file_ops.h>`), which has its stack in internal RAM and only exists while work is queued.
- Where `file_ops` can't be used, the code creates a similar temporary task with a stack in internal RAM, which only exists while the file operations are ongoing.

## Consequences

- Long-lived tasks don't hold internal RAM for their stacks.
- File operations are asynchronous to the caller, which queues the work and waits for its completion.
- Work on the `file_ops` task runs one at a time, so a slow file operation delays the others.
- The `file_ops` stack must fit the deepest work that is queued on it.
