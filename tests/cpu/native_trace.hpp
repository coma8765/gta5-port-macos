// Synthetic two-block chain and a guard exit after successful entry.
static constexpr uint8_t image[] = {0x90, 0x90, 0xcc};
static constexpr Span spans[] = {{0x100000, image}};
static PS5_ARM_BLOCK void chain(Machine& m) {
    for (unsigned i = 0; i < 2; ++i) {
        if (!m.enter(0x100000 + i, 1, 1)) return;
        m.commit(0x100001 + i, m.left - 1);
    }
}
static PS5_ARM_BLOCK void guard(Machine& m) {
    if (m.enter(0x100002, 1, 1)) m.refuse(0x100002, m.left);
}
static constexpr Entry entries[] = {{0x100000, chain}, {0x100002, guard}};
