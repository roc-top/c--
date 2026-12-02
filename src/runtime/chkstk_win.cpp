// Keep the toolchain's Win64 stack probe (__chkstk_ms).
// Language stack spans are fully committed and checked before entering a large
// frame, so probing their pages is safe. Native g0 stacks, however, rely on the
// probe to touch each guard page and commit more stack. Replacing it with a
// no-op skips those guards and breaks Windows exception unwinding.
