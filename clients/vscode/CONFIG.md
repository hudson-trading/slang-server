# Configuration Settings

- `slang.formatters`: array = []

  List of formatter configurations. Each entry specifies a command, directories to format, and language IDs. File input is sent to stdin, and formatted output is read from stdout.

- `slang.inactiveRegions.style`: string = "opacity"

  How to visually indicate inactive preprocessor regions.

  Options:
  - opacity
  - background
  - none
- `slang.inactiveRegions.opacity`: number = 0.55

  Opacity of inactive regions (used only when style is "opacity").

- `slang.inactiveRegions.backgroundColor`: string = "#1212124C"

  Background color for inactive regions (used only when style is "background").

- `slang.path`: path

  Run "slang: Restart Language Server" to apply changes to the server path.

  Platform Defaults:

    linux:   `slang-server`

    mac:     `slang-server`

    windows: `slang-server.exe`

- `slang.args`: array = []

  Arguments to pass to the slang-server. These are different from slang flags; for those open `.slang/server.json`. Run "slang: Restart Language Server" to apply changes.

- `slang.debugArgs`: array = []

  Arguments to pass to slang-server when debugging. Run "slang: Restart Language Server" to apply changes.

- `slang.launchCommand`: string = "${LS_LAUNCH_CMD}"

  Command used to start the language server. Must contain the ${LS_LAUNCH_CMD} placeholder, which is replaced with the resolved slang.path plus slang.args (or slang.debugArgs when debugging). Use this to wrap the server in a setup script or submit it to a cluster (for example bsub). Run "slang: Restart Language Server" to apply changes.
