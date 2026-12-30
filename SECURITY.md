# Security Policy

## Supported versions

FLOW ships as a single rolling line of named releases. Only the **latest published release** receives fixes. If you're on an older build, please update before reporting an issue.

| Version | Supported |
|---|---|
| Latest release | Yes |
| Older releases | ❌ |

## Reporting a vulnerability

**Please do not open a public issue for security vulnerabilities.**

Report privately:

**GitHub Security Advisories.** Open a private report at
   <https://github.com/dominikkoenitzer/Flow/security/advisories/new>.

Please include:

- Your FLOW build (the `flow` rolling release, or the commit if you built from source) and your Windows version.
- A description of the issue and its impact.
- Step-by-step reproduction, and a proof-of-concept if you have one.

You can expect an acknowledgement within a few days. Once a fix is ready, it will go out in the next release and you'll be credited if you'd like.

## Scope, and what is not a vulnerability

FLOW is, by design, a privileged input-automation tool. The following are inherent to that design and are **not** considered vulnerabilities:

- **It requires Administrator rights.** Windows does not let a normal process replay input into an elevated window or record input while one has focus, so FLOW runs elevated to work in every window.
- **Antivirus / SmartScreen warnings.** The binary is unsigned and uses global input hooks, so some engines flag it. That is a false positive inherent to this category of software. Verify the published SHA-256 if you want assurance the download is intact.
- **It can synthesize input.** Recording and replaying keystrokes/clicks is the entire purpose of the tool.
- **`FLOW.exe --play` plays a macro file.** A second launch hands the file to an open FLOW window with a window message. Windows only delivers that message from another elevated process, so a non-elevated program cannot start a run that way without the UAC prompt.
- **A `.rec` file can be dropped onto the window from any program.** An ordinary Explorer is not elevated, so Windows cannot tell its drop from another program's. FLOW names the file and asks before it opens it, with No as the default.

Genuine security issues are in scope and very welcome: memory-safety bugs reachable from a crafted `.rec` macro file, privilege-escalation paths beyond the intended elevation, unsafe handling of the settings and macro files, or a way for a non-elevated process to make an open FLOW window play a macro.
