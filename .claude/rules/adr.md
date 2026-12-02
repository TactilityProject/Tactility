# Architecture Decision Records

Architectural decisions are recorded in `Documentation/adr/`. Read the relevant ADRs before changing something they cover, and follow `Documentation/adr/README.md` when adding one (copy `0000-template.md`, number sequentially, add it to the index).

- When a change makes or changes an architectural decision (e.g. a new convention, constraint or approach that other code must follow), propose an ADR for it. Ask the user before creating one.
- When an ADR is added or changed, update the related rules in `.claude/rules/`: keep the actionable instructions there and refer to the ADR (e.g. "(ADR 0007)") instead of repeating its reasoning.
