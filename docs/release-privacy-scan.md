# Release privacy and secrets scan

State on 2026-11-28 (rel-eng round, host only), tree and history of `main`
at `2cb3249` plus every local branch (336 commits reachable from all refs,
549 tracked files, no tag, no stash entry). Personal values are described
here, never reproduced.

Result in one paragraph: no credential, key, token, e-mail address, user
name, home-directory path, MAC address, machine serial number, disk or
machine UUID, Wi-Fi name or IPv6 address is in the tree or in the history.
Two values of the network setup were in the tree and are removed by this
round; both remain in the history. The commit metadata carries one
identity, as listed under "Commit metadata".

## Method

Tree: `git grep -nIP` over every tracked file, one pattern class at a time.
History: the same patterns over (a) the added and removed lines of
`git log --all -p`, (b) the merge diffs (`git log --all -m -p --merges`),
(c) the tree of every reachable commit (`git grep` over
`git rev-list --all`) for the classes that would be personal, and (d) the
commit messages (`git log --all --format=%B`). The 53 binary files (`*.g4c`,
`*.g4i` simulator captures) were read with `strings`. No file was ever
deleted from the history (the set of paths ever committed equals the set
tracked now), so the history holds no removed file to examine.

| Class | Pattern (summary) |
|---|---|
| Known local values | the account names, host alias, addresses and container name of the git-ignored `CLAUDE.local.md`, the Windows account name of the build host, the remote's account name, the mail domain of the commit identity |
| Private IPv4 | RFC 1918 ranges, link-local |
| Any IPv4 | four dotted decimal octets |
| IPv6 | link-local, unique-local and global prefixes |
| Home directories | `/home/<name>`, `/Users/<name>`, `<drive>:\Users\<name>`, `/mnt/c/Users`, `/c/Users` |
| E-mail | `local@domain.tld` |
| MAC | six colon-separated hex octets |
| UUID | 8-4-4-4-12 hex |
| Serials | `serial number`, `S/N`, `dmidecode`, `product_uuid`, `machine-id`, `ID_SERIAL`, `wwn-`, `ata-<model>_<serial>` |
| Keys and tokens | SSH public and private keys, GitHub/GitLab/AWS/Slack token prefixes, `password=`/`secret=`/`api_key=`/`token=` assignments |
| Wi-Fi | `SSID`, `ESSID`, `BSSID`, `wpa_`, wireless interface names, `nmcli` |
| Host names | `user@host` prompts, `hostname`, Windows default machine names, `.local`/`.lan` |

## Hits in the tree

Counts are matching lines before this round's fix; line numbers refer to
`2cb3249`.

| Class | Lines | Personal | Harmless hardware or project information | False positive |
|---|---|---|---|---|
| Known local values | 1 | 1 | 0 | 0 |
| Private IPv4 | 13 | 1 (placeholder, see below) | 0 | 12 |
| Any IPv4 | 164 | 0 beyond the line above | 0 | 163 |
| IPv6 | 0 | | | |
| Home directories | 3 | 0 | 0 | 3 |
| E-mail | 11 | 0 | 0 | 11 |
| MAC | 0 | | | |
| UUID | 3 | 0 | 2 | 1 |
| Serials | 2 | 0 | 1 | 1 |
| Keys and tokens | 0 | | | |
| Wi-Fi | 1 | 0 | 0 | 1 |
| Host names | 5 | 0 | 1 | 4 |

### Personal (2 lines, both fixed in commit `fb23771`)

| File:line (at `2cb3249`) | What | Fix |
|---|---|---|
| `docs/toolchain.md:332` | the SSH host alias once used for the laptop, a name chosen by the owner | sentence reworded without the alias |
| `scripts/deploy-to-x200.ps1:35` | an example address in a private IPv4 range in the script's help text. It is a placeholder, not the laptop's address, but it is in the same class of value the rules exclude | replaced by a documentation address (RFC 5737) |

Nothing from `CLAUDE.local.md` (account name on the laptop, the laptop's
address, the container name of the host) appears in any tracked file.

### Harmless hardware or project information (kept)

| File:line | What |
|---|---|
| `docs/hardware/x200s-probe.txt`, `docs/hardware/x200s-probe-root.txt` (whole files) | inventory of the laptop: CPU model, PCI and subsystem IDs, kernel command line, i915 parameters and capabilities, package versions, Xorg log excerpt. The files were sanitised before they were committed: the root file system UUID reads `<redacted>` and the account name reads `user` |
| `docs/hardware/x200s-probe.txt:3-4` | the host name printed by `hostname` and `uname -a`. It equals the model designation. Whether it is the machine's real host name or a substitute could not be determined from the repository: for the owner to confirm |
| `docs/hardware/x200s-probe.txt:4` | kernel version string with a local suffix and the build time stamp with a time-zone abbreviation |
| `docs/hardware/x200s-probe.txt:144-145` | EDID of the panel: manufacturer and model code, serial field 0, manufacture week and year. A panel model, not a unit serial |
| `docs/hardware/x200s-probe-root.txt:307-308` | `deviceUUID`/`driverUUID` of llvmpipe: derived from the Mesa version string, the same on every machine |
| `docs/research/03-mesa-architecture-map.md:381`, `docs/research/04-kernel-i915-uapi-gen4.md:596`, `docs/research/06-testing-conformance-devloop.md:891`, `docs/toolchain.md:263-266` | the checkout's path on the build host (drive, two directory levels, the repository name). No account name in it |
| `docs/toolchain.md:57-147` (section 2) | configuration of the Windows build host as diagnosed on 2026-11-22: optional-feature states, WSL and Docker versions, the name of the default WSL distribution, the fact that the machine has two EFI system partitions. Not identifying; the owner may still prefer to trim it for a public reader |
| `scripts/x200-probe.sh:23` | the probe script names its report after `hostname`; reports are git-ignored (`x200-probe-*.txt`) and land in the git-ignored `reference/` |

### False positives

- IPv4-shaped (163 lines in 50 files): CTS, loader, LLVM and package
  version numbers (`1.4.7.1`, `15.0.0.0`, `2.4.113-2~ubuntu0.22.04.1`),
  conformance versions (`0.0.0.0`, `1.3.1.1`), section numbers of the Intel
  PRM (`4.8.1.4`, `11.3.4.5`) in `docs/design/`, `docs/research/`,
  `driver/STATUS.md`, the simulator sources and tests, and the elk patches.
  The 12 "private range" lines are PRM sections beginning with `10.`.
- E-mail-shaped (11 lines): mailing-list archive URLs in
  `docs/research/01-prior-art.md` (lines 119, 125, 385, 658, 806-809, 817),
  a message-id URL in `docs/research/04-kernel-i915-uapi-gen4.md:612` (also
  the UUID-shaped hit), and the systemd unit `modprobe@drm.service` in
  `docs/hardware/x200s-probe-root.txt:86`.
- Home directories (3 lines): `fs_homepath` and screenshot directories of
  the game under a work directory (`scripts/apps/q3-run.sh:68`,
  `toolchain/apps-shim.sh:248,254`).
- Serials: the rule text in `CLAUDE.md:77`.
- Wi-Fi: "SSID" as the PCI subsystem ID of an audio codec in an Intel
  specification update (`docs/research/07-gen4-workarounds-catalogue.md:233`).
- Host names: `.local` in file names (`.gitignore:47,61`, `CLAUDE.md:54`)
  and "user@ip-address" as a literal placeholder
  (`scripts/deploy-to-x200.ps1:158`).
- Binary captures (`driver/src/intel/vulkan_gen4/sim/tests/**/*.g4c`,
  `*.g4i`): no path, name or address string.

## Hits that exist only in the history

| Commits | File | What | Class |
|---|---|---|---|
| `a49e3df` (first commit) to `2cb3249`: every commit before `fb23771` | `docs/toolchain.md` | the SSH host alias | personal (a host name) |
| the same range | `scripts/deploy-to-x200.ps1` | the placeholder address in a private range | placeholder |

No other class has a history-only hit: the history scans return exactly the
lines listed for the tree. Commit messages contain no address, path, name
or e-mail address. One commit message contains the words "generated with"
in a sentence about SPIR-V headers (a false positive of the attribution
check); no commit has an attribution, co-author or sign-off line.

What a rewrite would take, should the owner want the two values gone from
the history: `git filter-repo --replace-text <file>` with the two strings
(or `git filter-branch --tree-filter` with `sed`), over all refs. Every
commit hash changes, so the agent worktrees and their branches (listed in
`docs/release-1.0.md`, "Release engineering") have to be removed or
re-created first, the hashes quoted in `driver/STATUS.md`, in
`docs/` and in commit messages (`g4vk-<hash>` build names are source-tree
hashes, not commit hashes, and stay valid) stop resolving, and it has to
happen before the first push. The repository has a remote configured but no
remote-tracking branch, so nothing indicates a push so far. Given that one
value is a placeholder and the other a short alias with no address
attached, leaving the history as it is looks acceptable; the decision is
the owner's.

## Commit metadata

What a reader of the public history sees for all 336 commits, author and
committer alike:

- one name: a two-letter initialism;
- one e-mail address: a mailbox at a personal domain whose name reads like
  a first initial and a surname. The owner has stated that publishing this
  address is fine;
- commit time stamps from 2026-11-24 to 2026-11-28, all with the UTC
  offset -05:00 (the probe report's kernel build stamp names the matching
  time zone).

Not part of the tracked content but visible after a push: the remote URL
names the hosting account.

## Not covered

- Git-ignored material (`artifacts/`, `reference/`, `third_party/`,
  `CLAUDE.local.md`) was not scanned: it is not published by a push. A
  binary release built from `artifacts/` needs its own check. By
  construction `X200-BUILD-INFO.txt` holds versions, hashes, the build
  date and the meson options, no host or user name
  (`toolchain/build-mesa.sh`), and the build runs in a container under
  `/work`, so the debug information should carry container paths only;
  neither was verified on a tarball in this round.
- Images: none are tracked.
