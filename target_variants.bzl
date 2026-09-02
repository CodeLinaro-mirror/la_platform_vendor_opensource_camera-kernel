targets = [
    # keep sorted
    "shikra",
]

shikra_tiny_targets = [
    # keep sorted
    "shikra_tiny",
]

le_variants = [
    # keep sorted
    "perf",
    "debug-defconfig",
    "consolidate",
]

shikra_tiny_variants = [
    # keep sorted
    "consolidate",
    "perf",
]

def get_all_le_variants():
    return [(t, v) for t in targets for v in le_variants] + \
           [(t, v) for t in shikra_tiny_targets for v in shikra_tiny_variants]

def get_all_variants():
    return get_all_le_variants()
