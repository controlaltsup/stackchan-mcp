#pragma once
// "<git short hash> <build date>" from scripts/fw_version.py; build date
// only when that script did not run (e.g. the native test env).
#ifndef FW_VERSION
#define FW_VERSION __DATE__ " " __TIME__
#endif
