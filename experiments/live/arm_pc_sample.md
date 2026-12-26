# Native owner thread sampling

For an Apple silicon diagnostic build with the live tests enabled, configure
with `-DPS5_ARM_PC_SAMPLE=ON`. The default is OFF. Build `ps5_live` and
`arm_pc_sample_test` and run `ctest -R '^cpu\.arm_pc_sample$' --no-tests=error`
in the build directory.

Use a fresh private working directory for each local realtime launch. Set
`PS5_EXPERIMENT_ARM_NATIVE=1` and `PS5_ARM_PC_SAMPLE=1821:1940` in the launch
environment for an inclusive interval of this length. Choose a first frame of
at least 2 and at most 600 frames ending within the launch. Use zero frame lag
when comparing the boundaries with the previous guest return. The launch
reports an unscored diagnostic marker. Use a separate uninstrumented build
for performance comparisons.

Keep `arm-pc.tsv` private. It contains the local image identifier, counts,
guest return boundaries and timestamps with main-image offsets. A dash means
the instruction was outside that image. Check the matching executable and
frame sequence, both count totals, zero truncation and zero read failures
before analysis. Reject missing or incomplete files. The sampler observes
only the thread returning frames. Jittered sleep, scheduling delays and waits
affect the sample distribution. It measures neither retired work nor the
elapsed cost of removing an instruction.
