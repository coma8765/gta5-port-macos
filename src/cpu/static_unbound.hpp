// Build the shared launcher and qualification controls without embedding
// a title. Only a separately linked worker receives a generated Program.
#define PS5_ARM_STATIC_UNBOUND 1
#define PS5_ARM_NATIVE_REGISTRY 1
#define PS5_ARM_FIXED_READ_PLAN 1
#define PS5_ARM_DISPATCH_PLAN 1
static constexpr std::array<Program, 0> programs{};
static constexpr std::array<uint64_t, 0> fixed_read_pages{};
