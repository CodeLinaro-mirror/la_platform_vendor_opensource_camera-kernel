load("@bazel_skylib//rules:write_file.bzl", "write_file")

common_configs = [
    "CONFIG_SPECTRA_ISP=y",
    "CONFIG_SPECTRA_ICP=y",
    "CONFIG_SPECTRA_SENSOR=y",
]

# Shikra specific configs (no ICP support)
shikra_configs = [
    "CONFIG_SPECTRA_ICP=n",
    "CONFIG_SPECTRA_OPE=y",
    "CONFIG_SPECTRA_TFE=y",
    "CONFIG_ENABLE_US_API=y",
    "CONFIG_SHIKRA=y",
    "CONFIG_SPECTRA_SECURE=y",
]

# Shikra tiny (low RAM) specific configs: CSF is not supported on this variant
shikra_tiny_configs = [
    "CONFIG_SPECTRA_ICP=n",
    "CONFIG_SPECTRA_OPE=y",
    "CONFIG_SPECTRA_TFE=y",
    "CONFIG_ENABLE_US_API=y",
    "CONFIG_SHIKRA=y",
    "CONFIG_SPECTRA_SECURE=n",
]

project_configs = select({
    # Project-specific configs
    ":no_project": [],
    ":shikra": shikra_configs,
    ":sa2390": shikra_configs,
    ":shikra_tiny": shikra_tiny_configs,
})

"""
Return a label which defines a project-specific defconfig snippet to be
applied on top of the platform defconfig.
"""

def get_project_defconfig(target, variant):
    rule_name = "{}_{}_project_defconfig".format(target, variant)

    write_file(
        name = rule_name,
        out = "{}.generated".format(rule_name),
        content = common_configs + project_configs + [""],
    )

    return rule_name
