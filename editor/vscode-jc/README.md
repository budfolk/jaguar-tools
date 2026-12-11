# jc for Visual Studio Code

Syntax colours, comment toggling (Ctrl+/), bracket matching and indentation for `.jc` files.

Install: copy this folder `jc-jaguar` into your VS Code extensions folder and restart VS Code.

```
xcopy /E /I editor\vscode-jc "%USERPROFILE%\.vscode\extensions\jc-jaguar-0.1.0"
```

On Linux and macOS: `cp -r editor/vscode-jc ~/.vscode/extensions/jc-jaguar-0.1.0`.

Projects made with `tools/jagnew.py` bring `.vscode/tasks.json`: Ctrl+Shift+B builds, and jagcc's error messages
(`game.jc:12: unknown name ...`) appear in the Problems panel with a link to the line. Run the other tasks
(run, cart, test) with "Tasks: Run Task".

License: MIT No Attribution (see LICENSE-games.md).
