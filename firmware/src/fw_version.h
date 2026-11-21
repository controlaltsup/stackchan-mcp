#pragma once
// FW_VERSION: "<git short hash>[+] <build date>" from scripts/fw_version.py
// (src/fw_version_gen.h, not committed); the compile date when that script
// did not run (e.g. the native test env).
#if __has_include("fw_version_gen.h")
#include "fw_version_gen.h"
#endif
#ifndef FW_VERSION
#define FW_VERSION __DATE__ " " __TIME__
#endif
