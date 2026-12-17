## 42EDK II — repeatable update test

This prerelease is for testing update prompts, downloads and installation on PS4. It is isolated from the regular Latest channel.

* The package reports **1.20**. The test index advertises **1.21** and **v0.0.3-test**. These are simulated update labels.
* Both downloads use the same build as the test package. Reopen the test app to repeat the check. An identical installed firmware keeps its existing backup.
* 42EDK II uses the Orbis confirmation dialog for app updates. Firmware uses a separate in-app prompt.
* Install the test PKG once. After approving an app update, close and reopen 42EDK II. The launcher verifies the signed index and application, then starts the updated manager. Check the log for “updated manager 1.20 running”. This handoff still needs hardware verification.

Install a regular build to return to the normal update channel.
