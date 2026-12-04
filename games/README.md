# Game profiles

Per-game profiles (recompiler configuration, native handlers, build and play scripts) are not kept in this
repository. The launcher builds any disc through the generic pipeline (`tools/ps2port`); a profile folder placed here
(`games/<id>/`, with its `setup.json` and `port.toml`) is used when present and is ignored by git.
