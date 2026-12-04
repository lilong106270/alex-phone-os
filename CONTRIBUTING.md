# Contributing to Alex Phone OS

Thanks for helping build Alex Phone OS. The workflow is deliberately
stepwise:

1. **Fork and branch.** Work on a branch in your fork; open a pull request
   against `main` when ready.
2. **One small change at a time.** Small, single-purpose commits with a
   clear message. The project advances in named steps (e.g. CSS-S6);
   say which step your change belongs to.
3. **Verify before you claim.** State what you ran: build variant
   (`BOARD=virt` or `gauguin`), which test modes passed, and on what
   (QEMU or real hardware). A step is only "closed" with its acceptance
   evidence recorded in `CHECKPOINT.md`.
4. **Generated files stay generated.** `images.bin` / `tiles.bin` and
   build outputs are not committed; their generators are (see
   `BUILDING.md`).
5. **No secrets, ever.** No private keys, tokens, or credentials in
   commits. Store signing keys are generated locally.

Progress documents (`PROGRESS.md`, the README snapshot) are synced from
the maintainer's working tree; expect them to be refreshed rather than
hand-edited in PRs.
