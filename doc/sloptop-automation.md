<!--
  - SPDX-FileCopyrightText: 2026 Sloptop contributors
  - SPDX-License-Identifier: GPL-2.0-or-later
-->

# Sloptop automation

Sloptop’s master is the integration branch for the experiment. The development loop uses one temporary `dot/sloptop-` pull request at a time to run the fork’s checks, then integrates the verified change into master. It does not open or merge anything upstream.

## Prepare a slice for upstream review

1. Open **Actions → Prepare for Upstream → Run workflow** on Sloptop. Leave the branch set to `master`.
2. Enter the full SHA of a tested Sloptop master revision, then list the full SHAs of the commits to take, in dependency order. Use only commits in that revision’s history. Do not select fork branding or automation.
3. Open the review issue the run creates in Sloptop. It records the pinned fork revision, current Nextcloud master revision, candidate SHA, Linux build and CTest result, and links to the candidate patch and build evidence. If the replay conflicts, the issue links to the failed step instead.

The workflow does not open an upstream PR. The hosted check does not cover macOS, Windows, packaging, signing, or side-by-side installation. A successful Linux run is not approval to submit the patch upstream.
