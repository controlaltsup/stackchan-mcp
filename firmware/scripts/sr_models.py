"""Flash the ESP-SR models (WakeNet/MultiNet) into the "model" partition.

pioarduino does not do this on its own; the Arduino IDE does it through the
esp_sr_16 partition scheme (upload.extra_flags). The offset must match the
"model" row of partitions_sr.csv.
"""

from os.path import isfile, join

Import("env")  # noqa: F821 - SCons injects Import and the requested environment.

MODEL_OFFSET = "0x890000"
MODEL_PARTITION_SIZE = 0x400000

libs = env.PioPlatform().get_package_dir("framework-arduinoespressif32-libs")  # noqa: F821
models = join(libs, env.BoardConfig().get("build.mcu"), "esp_sr", "srmodels.bin")  # noqa: F821
if not isfile(models):
    raise RuntimeError(f"ESP-SR models not found: {models}")
from os.path import getsize  # noqa: E402

if getsize(models) > MODEL_PARTITION_SIZE:
    raise RuntimeError("srmodels.bin does not fit the model partition")
env.Append(FLASH_EXTRA_IMAGES=[(MODEL_OFFSET, models)])  # noqa: F821
print(f"ESP-SR: {models} ({getsize(models)} bytes) -> {MODEL_OFFSET}")
