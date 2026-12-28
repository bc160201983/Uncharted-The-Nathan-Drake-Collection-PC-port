---
name: Crash report
about: Report a crash or freeze with the hardware details, boot.log and crash report
title: "[Crash] "
labels: ""
---

## What were you doing when it crashed?

<!-- Describe what you were doing and whether it happens every time. -->

## Crash details

<!-- Paste the crash details here. The launcher's "Create GitHub crash report" button fills this in automatically. -->

## Hardware and software

- Port version:
- Game and version (for example Uncharted 2, CUSA02826, update 1.02):
- Windows version:
- CPU:
- GPU and driver version:
- RAM:
- Graphics settings (upscaler, frame generation, HDR, frame limit):

## Logs

If the launcher's **Create GitHub crash report** button filled this report, the complete crash report and boot.log may be linked above as a permanent, client-side encrypted PrivateBin paste (if the upload succeeded); otherwise they are in the collapsible sections below. The decryption key is only in the link's `#` fragment and is never sent to the server; keep that link.

If you are reporting manually, please paste the complete text of these files into collapsible sections (click **Preview** to check them); do not attach the text logs as files:

<details>
<summary>boot.log</summary>

```text
paste boot.log from analysis\<game>\boot.log here
```

</details>

<details>
<summary>crash report (crash-*.txt)</summary>

```text
paste the crash report from analysis\<game>\crashes\ here
```

</details>

<details>
<summary>launcher-last-run.log, when the launcher started the game</summary>

```text
paste launcher-last-run.log from analysis\uncharted-user\ here
```

</details>

The binary crash dump (`crash-*.dmp`, when one was written) cannot be pasted as text; leave it in the crash folder if a maintainer asks for it.
