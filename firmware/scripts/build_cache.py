"""Keep the linked firmware out of build_cache_dir.

It is different in every build (FW_VERSION has the time), so caching it would
only add about 80 MB to the disk each time.
"""

Import("env")  # noqa: F821 - SCons injects Import and the requested environment.

env.NoCache(  # noqa: F821
    [
        env.File("$BUILD_DIR/${PROGNAME}.elf"),  # noqa: F821
        env.File("$BUILD_DIR/${PROGNAME}.bin"),  # noqa: F821
    ]
)
