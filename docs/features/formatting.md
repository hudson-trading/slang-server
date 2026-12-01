# Formatting

`slang-server` formats documents by running an external formatter, configured in `.slang/server.json`. This works in any editor.

For Example:
```json
"formatters": [
    {
        "command": "/path/to/formatter --flagfile=path/to/flags.txt --column_limit 100 -",
        "dirs": [
            "path/to/project1",
            "path/to/project2"
        ],
        "excludeDirs": ["path/to/project1/generated"],
        "timeout": 5000
    }
]
```

- `command` runs without a shell. The document is written to its stdin and the formatted text is read from its stdout. `{file}` is replaced with the document path, and environment variables are expanded.
- `dirs` are the directories to format, relative to the workspace root. The whole workspace is formatted if omitted.
- `excludeDirs` are directories to leave unformatted. They take precedence over `dirs`.
- `timeout` is how many milliseconds to wait before stopping the formatter (default `2000`; `0` disables the limit).

A document uses the first entry whose directories contain it. A non-zero exit status or empty output is reported as an error and leaves the document unchanged.

## slang-format

The server automatically uses the project scope from `.slang/format.json` when the configured executable is `slang-format` or `slang-format.exe`. Pass the document path so the same config is discovered by [slang-format](https://github.com/hudson-trading/slang-format).

```json
"formatters": [
    {
        "command": "slang-format --assume-filename {file}"
    }
]
```

Before launching the selected command, the server looks up the nearest `.slang/format.json` from the document's directory. It returns zero edits for a document outside a nonempty `projectPaths` list or under a directory named in `excludeDirectoryNames`. Project paths are files or directories relative to the directory containing `.slang/`. If no config is found, the server runs the command normally.

Commands that pass `--config` or `--config-json` use their explicit configuration. Set `useSlangFormatScope` to `true` to apply the nearest project's scope to a wrapper command, or to `false` to disable the check for an entry.

## Format on save

To format on save in VSCode, add the following to your user settings:
```json
"[systemverilog]": {
    "editor.formatOnSave": true
}
```

## VSCode settings

VSCode users can also configure formatters in the VSCode settings. These run in the extension rather than the server.

```json
"slang.formatters": [
    {
        "command": "/path/to/formatter --flagfile=path/to/flags.txt --column_limit 100 -",
        "dirs": [
            "path/to/project1",
            "path/to/project2",
        ],
        "languageIds": ["systemverilog"],
        "timeout": 5000,
    },
]
```

`timeout` is how many milliseconds to wait before stopping the formatter (default `2000`; `0` disables the limit). The formatter runs in the background, so VSCode stays responsive, and editing the file or cancelling the save stops it.
