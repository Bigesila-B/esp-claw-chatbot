# Edge Agent Guide

## FATFS Image Layout

Source content for all FAT partitions lives under a single tree, with one
subdirectory per partition:

```text
application/edge_agent/fatfs_image/
├── storage/   # → storage partition (writable, mounted at /fatfs)
└── system/    # → system partition (read-only seed, mounted at /system)
```

Each subdirectory is copied into its own build-time staging directory:

```text
application/edge_agent/build/fatfs_image/        # storage staging
application/edge_agent/build/system_fs_image/    # system staging
```

Each board can also provide optional board-specific FATFS content under its own board directory. This content is overlaid onto the `system` partition:

```text
application/edge_agent/boards/<vendor>/<board>/fatfs_image/
```

During the build, `application/edge_agent/CMakeLists.txt` first copies the base `fatfs_image/system/` directory into the system staging dir, then copies the selected board's `fatfs_image/` directory if it exists. The selected board path comes from the generated `components/gen_bmgr_codes/CMakeLists.txt`, which is produced by `idf.py bmgr`.

If a board-specific file has the same relative path as a base system file, the board-specific file overwrites the base file in `build/system_fs_image/`. This lets a board replace firmware-baked defaults such as skills, scripts, and static assets without changing the shared base image. Board `fatfs_image/` content targets the SYSTEM image only; hidden board folders are not considered.

Skill manifests and built-in Lua scripts/docs are synced into `build/system_fs_image/` so they end up on the read-only system partition; the writable storage partition can be reformatted at runtime and re-seeded from `/system` without losing them.


## Quick Start

### Prerequisites

- ESP-IDF is installed and exported
- `ESP-IDF v5.5.4` is recommended

```bash
. <your-esp-idf-path>/export.sh
```

### Configuration

To make `esp-board-manager` easier to use, first install the helper package with `pip install esp-bmgr-assist`. You only need to do this once in a given ESP-IDF environment.

1. Generate board support files:

```bash
cd application/edge_agent
idf.py bmgr -c ./boards -b esp32_S3_DevKitC_1
```

> `idf.py bmgr -c ./boards -b <board_name>` generates the configuration for the specified board. Available board names can be found in the `boards` directory.

2. Configure Wi-Fi, LLM, IM, search engine, and related parameters:

The key demo settings include:

- Wi-Fi SSID / Password
- LLM API Key / Provider / Model
- QQ App ID / App Secret
- Telegram Bot Token
- Brave / Tavily Search Key
- Timezone

Key Notes:

- IM bot token: available from Telegram [@BotFather](https://t.me/BotFather) or [QQ Bot](https://q.qq.com/qqbot/openclaw/login.html)
- LLM API key: available from [Anthropic Console](https://console.anthropic.com), [OpenAI Platform](https://platform.openai.com), or [Alibaba Cloud Bailian](https://bailian.console.aliyun.com/#/api-key)

You can adjust compile-time default values through `menuconfig`:

```bash
idf.py menuconfig
```

3. Build and flash a new device.

```bash
idf.py build
idf.py flash monitor
```

Use `idf.py storage-flash` on a new device if you want to install the sample files. This explicit target overwrites writable storage.

### Update a device with existing data

From `application/edge_agent`, build with the same board and partition layout already installed on the device.

```bash
idf.py -B build build
python tools/flash_update.py --build-dir build --port COM3
```

The updater compares the installed and built partition tables before it writes the app. It preserves NVS, chat history, and installed voice models. Add `--with-system` when updating bundled skills or other read-only system files. On a device with multiple app slots, provide its currently active `--app-slot` (for example, `ota_0`). Use `--check-only` to confirm the plan before writing.

The updater stops on any layout mismatch. To switch layouts, first back up the device and check that its data fits the new storage partition before reprovisioning and restoring it.

## Optional LingTTS offline speech

The LingTTS build target is intended for an ESP32-S3 with 16 MiB Flash. Download and extract the [LingTTS 0.2.0-rc2 community SDK](https://github.com/LingCoreX-AI/LingTTS/releases/tag/v0.2.0-rc2), then generate the board support and build the Web UI as usual. From `application/edge_agent` build the optional firmware with a separate config:

```bash
idf.py -B build-lingtts -D SDKCONFIG=build-lingtts/sdkconfig \
  -D EDGE_AGENT_LINGTTS_SDK=/absolute/path/to/lingtts-sdk-0.2.0-rc2-community build
```

The 16 MiB LingTTS layout keeps the 8 MiB layout's partition addresses and adds a 3 MiB slot in the upper half of Flash. The standard 16 MiB layout has a different storage address and a larger storage partition. Use the update tool for an existing LingTTS installation and follow the backup and migration procedure when switching layouts.

Open **Model configuration → Cloud image and speech models → Offline speech**. Select a voice and choose **Download and install on device** once the ESP32 has internet access over Wi-Fi. The device tries the GH-Proxy download mirrors before the official GitHub link. It resumes interrupted transfers across sources that return the expected byte range. The device checks the model and dictionary against the official SHA-256 digest before activation. For manual installation, import the SDK archive for Mandarin voice A, or select both the SDK and official voice B archives for voice B. Both use the SDK's compact dictionary. When using the ESP hotspot, you can copy the download address, download with an internet connection, then reconnect to the hotspot and import from your browser. Uninstall the current voice before switching.

Use **Default TTS** on that page to switch `/tts` and automatic voice replies between LingTTS and any enabled cloud speech profile. **Automatic** prefers LingTTS and uses the first enabled cloud speech profile when no offline voice is installed. LingTTS synthesizes offline and limits each WAV to 256 KiB of PCM (about eight seconds). The model and dictionary are mapped from Flash.

LingTTS core resources use the [LingTTS Community License 1.0](https://github.com/LingCoreX-AI/LingTTS/blob/main/licenses/LingTTS-Community-License-1.0.md). Keep the SDK license and third-party notices with any permitted firmware distribution.
