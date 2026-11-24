# Reference material manifest

Collected 2026-11-22 for the ThinkPad X200/X200s (GM45, GMA 4500MHD, PCI 8086:2a42) Vulkan 1.1 driver project.

- All files live under `reference/` (git-ignored). Rebuild with `pwsh -File scripts/fetch-reference.ps1`
  (idempotent: skips files whose SHA256 already matches; verifies magic bytes and SHA256 of every download).
- Downloads are untrusted data. Nothing in `reference/` is to be executed.
- 39 files, 158,904,090 bytes (151.5 MiB) in total.
- Every source URL below was fetched successfully on 2026-11-22. `web.archive.org/web/<timestamp>id_/` URLs are
  pinned Wayback Machine snapshots returning the original bytes; they are used where the origin is dead,
  blocks non-browser clients (intel.com answers HTTP 403 to curl), or now serves a newer document.
- Titles, revisions and document numbers were read from the first page of each PDF with `pdftotext`.

## Licence legend

| Code | Meaning |
|---|---|
| L-PRM | Intel open-source PRM. Front matter of 965 Vol 1 (page 2) reads "Creative Commons License – You are free: to Share – to copy, distribute, display, and perform the work. Under the following conditions: Attribution. … No Derivative Works. You may not alter, transform, or build upon this work." The same Attribution / No Derivative Works wording was confirmed in the G45 Vol 1a and Ironlake Vol 1 Part 1 front matter. The licence **version number is not stated** in the extracted text: "CC BY-ND 3.0" is UNVERIFIED as to version; treat as CC BY-ND (verbatim redistribution allowed, no modified copies). Front matter of the other volumes not individually checked. |
| L-INTEL | Intel datasheet / spec update / brief. "Copyright Intel Corporation, all rights reserved" style notice, no redistribution grant found. Keep local, do not commit. |
| L-OPREGION | Intel IGD OpRegion spec, published on 01.org/intellinuxgraphics.org as a "Driver Programmer's Reference Manual". Licence text not checked: UNVERIFIED; treat as L-INTEL. |
| L-LENOVO | Lenovo copyright (© Lenovo 2010, 2012), free download from download.lenovo.com. Do not redistribute. |
| L-KHR | Khronos specification copyright. The GLSL.std.450 PDF front matter states the spec may not be reproduced or redistributed without Khronos permission (members may redistribute unmodified copies). Licence text of the Vulkan/SPIR-V PDFs not individually checked: UNVERIFIED; treat as no-redistribution. |
| L-APACHE | VK-GL-CTS repository content (Apache-2.0 per the repository; not re-checked for these two files: UNVERIFIED). |

## 1. Intel 965 Express / G35 Graphics PRM (Gen4) — `reference/intel-prm-965-g35/`

Index listed from <https://www.x.org/docs/intel/965/> (4 files; the same 4 files are duplicated in the parent directory <https://www.x.org/docs/intel/>).

| Title | Local path | Source URL | Size | SHA256 | Lic. | Why it matters |
|---|---|---|---|---|---|---|
| 965/G35 PRM Vol 1: Graphics Core (Jan 2008, rev 1.0a) | `intel-prm-965-g35/VOL_1_graphics_core.pdf` | https://www.x.org/docs/intel/965/VOL_1_graphics_core.pdf | 5,730,727 | `d8a515219c2ceba7d1b36997b3f0ee557d8af7c587981a961a3bf473a8cffd69` | L-PRM | Original Gen4 description of ring buffers, MI commands, GTT, surface formats; baseline that the G45 set amends. |
| 965/G35 PRM Vol 2: 3D/Media (Jan 2008, rev 1.0b) | `intel-prm-965-g35/VOL_2_3D_media.pdf` | https://www.x.org/docs/intel/965/VOL_2_3D_media.pdf | 2,342,568 | `ad75a29e29f27ca4545e131a1605c0f4ede953b80395cc8bd3862b03be450904` | L-PRM | Gen4 3D pipeline (VF/VS/GS/CLIP/SF/WM) state and 3DSTATE commands; diff against G45 Vol 2 to isolate G4X-only behaviour. |
| 965/G35 PRM Vol 3: Display Registers (Jan 2008, rev 1.0c) | `intel-prm-965-g35/VOL_3_display_registers.pdf` | https://www.x.org/docs/intel/965/VOL_3_display_registers.pdf | 4,725,306 | `0353cd0c26fd1f52fd5aab75104e2c6b01de58581f329ef34f00175520b9f3bc` | L-PRM | Display is owned by i915 KMS; background only (scanout formats for WSI). |
| 965/G35 PRM Vol 4: Subsystem and Cores (Jan 2008, rev 1.0d) | `intel-prm-965-g35/VOL_4_subsystem_core.pdf` | https://www.x.org/docs/intel/965/VOL_4_subsystem_core.pdf | 6,235,405 | `8781c4ca7935ab9bbecc45c22bf88aad19787b1e2f783d20650f84a2e2ceb888` | L-PRM | Gen4 EU instruction set, sampler, data port, URB, thread dispatch: what the shader backend targets. |

## 2. Intel G45 / "4 Series" Graphics PRM (Gen4.5, the GM45 generation) — `reference/intel-prm-g45/`

Index listed from <https://www.x.org/docs/intel/G45/>: exactly 5 files, all downloaded. No separate G45 media / VC-1 / AVC / SDVO supplement exists in that directory (see "Not found").

| Title | Local path | Source URL | Size | SHA256 | Lic. | Why it matters |
|---|---|---|---|---|---|---|
| G45 PRM Vol 1a: Graphics Core (Jan 2009, rev 2.0a, ref 321391-001) | `intel-prm-g45/Vol_1a_G45_core_updated.pdf` | https://www.x.org/docs/intel/G45/Vol_1a_G45_core_updated.pdf | 2,055,317 | `0e4d63c1f10a650c8c56dc9d53c3d61b28099f05e7504381e124c6d25be536ef` | L-PRM | Command formats/map (ch.4), register map (ch.5), memory objects and surface formats incl. compressed formats (ch.6), ring buffer and context registers (ch.8): defines which VkFormats are possible. |
| G45 PRM Vol 1b: Graphics Core (Jan 2009, rev 1.0a, doc 321392-001) | `intel-prm-g45/Vol_1b_G45_core.pdf` | https://www.x.org/docs/intel/G45/Vol_1b_G45_core.pdf | 2,503,949 | `20f4f4ca54fd75825148a453f6c435b38613e8eb9f695e1c6ff3b2d7c767c4e9` | L-PRM | MI_* commands (ch.3), graphics memory addressing and tiling (ch.4), command stream programming model, hardware status, interrupts (ch.5), BLT engine (ch.8): batch buffer and memory model. |
| G45 PRM Vol 2: 3D/Media (Feb 2009) | `intel-prm-g45/Vol_2_G45_3dmedia.pdf` | https://www.x.org/docs/intel/G45/Vol_2_G45_3dmedia.pdf | 2,754,658 | `f9b4d21c612b7bcb448c5545955b7cc3a87ba65a7207783fead42180890fc4c0` | L-PRM | **Primary document.** 3D pipeline overview and synchronisation (ch.2), VF (ch.3), VS (ch.4), GS (ch.5), SF (ch.7), WM incl. early depth/stencil and PS thread generation (ch.8), pixel pipeline state (ch.9). |
| G45 PRM Vol 3: Display Register (Jan 2009, rev 2.0a, doc 321394-001) | `intel-prm-g45/Vol_3_G45_register.pdf` | https://www.x.org/docs/intel/G45/Vol_3_G45_register.pdf | 2,057,348 | `e9357ccdb2801307bd63fd76673f40d280138a75194655629fe31cda0b8793a2` | L-PRM | Display registers; handled by i915, only needed to understand scanout constraints. |
| G45 PRM Vol 4: Subsystem and Cores (Feb 2009, rev 2.0a, doc 321395-001) | `intel-prm-g45/Vol_4_G45_subsystem.pdf` | https://www.x.org/docs/intel/G45/Vol_4_G45_subsystem.pdf | 2,669,935 | `dd5b1535e200e936d5155b4a256bbde56d6614802599c414b8e3a34b3b4c7398` | L-PRM | Subsystem topology, EUs, thread dispatch, messages (ch.2), sampler state and messages (ch.4), data port / render cache: surfaces, write commit, ordering (ch.5), later chapters: extended math, URB, EU ISA. Needed to judge what SPIR-V can be lowered to. |

Note: the title pages of Vol 1a/1b/3/4 still say "Intel 965G Express Chipset Family and Intel G35" below the "G45:" heading; this is how Intel published them.

## 3. Intel HD Graphics (Ironlake, Gen5) PRM, secondary cross-reference — `reference/intel-prm-ironlake/`

Index listed from <https://www.x.org/docs/intel/HD/> (13 files, all downloaded). Title pages read "Intel HD Graphics OpenSource PRM – For the all new 2010 Intel Core Processor Family", February 2010, rev 1.0. Identification of this set as Ironlake/Gen5 is by that title and date (the word "Ironlake" on the title page: UNVERIFIED).

Source URL for each file: `https://www.x.org/docs/intel/HD/<file name>`. Licence: L-PRM. Why: Gen5 is the closest documented relative of Gen4.5 and its text tags behaviour per device: Vol 2 Part 1 contains 74 lines mentioning [DevCTG] (the tag the G45 PRM uses for this generation; 87 such lines in G45 Vol 2) next to 211 mentioning [DevILK].

| Title | Local path | Size | SHA256 |
|---|---|---|---|
| Vol 1 Part 1: Graphics Core | `intel-prm-ironlake/IHD_OS_Vol_1_Part1_BJS.pdf` | 851,783 | `a0f14b721b61ce456cf8e0172d4e29b624841b0e66e644536da7afeb1f767301` |
| Vol 1 Part 2: MMIO, Media Registers & Programming Environment | `intel-prm-ironlake/IHD_OS_Vol_1_Part2_BJS.pdf` | 628,094 | `7a1110d2f48215ad6386fdcd8344e3fb4bb099850e9fcd577174981b1b0e3804` |
| Vol 1 Part 3: Memory Interface and Commands, Render Engine | `intel-prm-ironlake/IHD_OS_Vol_1_Part3_BJS.pdf` | 781,122 | `b2b6b287dd5f6e9eda460212791ce6b26f17e882db339bc75690e557df8a1284` |
| Vol 1 Part 4: Video Codec Engine | `intel-prm-ironlake/IHD_OS_Vol_1_Part4_BJS.pdf` | 399,402 | `6c9a029cd1a59e2ecd2f514ac1586fa6bd42fc9677aabae70dbe0e7e177a6d67` |
| Vol 1 Part 5: Blitter Engine | `intel-prm-ironlake/IHD_OS_Vol_1_Part5_BJS.pdf` | 899,654 | `d38142e63d3ffaa80142b951a79a166aff57dd32e537d6cc9cf401022841e6c0` |
| Vol 2 Part 1: 3D/Media – 3D Pipeline | `intel-prm-ironlake/IHD_OS_Vol_2_Part1_BJS.pdf` | 2,199,236 | `4d1e171b3405f1ca94a6f266cd336ca59bc5137a3ddfeca62e48583424064040` |
| Vol 2 Part 2: 3D/Media – Media | `intel-prm-ironlake/IHD_OS_Vol_2_Part2_BJS.pdf` | 2,494,522 | `5f6b27e0e82d95fdef895316c33c0d1a8e64acb883f48fd746cba1c5dadcbb9f` |
| Vol 3 Part 1: Display Registers | `intel-prm-ironlake/IHD_OS_Vol_3_Part1_BJS.pdf` | 583,014 | `fdf57bf0d5c2ebce4e0acf8eabb3e1b388bb26e4f13b92b9e157f8932f792a6b` |
| Vol 3 Part 2: Display Registers | `intel-prm-ironlake/IHD_OS_Vol_3_Part2_BJS.pdf` | 1,139,308 | `2123fddcfb9051b2f10eda07fa97c8fa5b607d7acdd4871a5d84332b9e2ce6be` |
| Vol 3 Part 3: North Display Registers | `intel-prm-ironlake/IHD_OS_Vol_3_Part3_BJS.pdf` | 711,735 | `c8cf4793fb5804da6885c32f327fa89a283366ed663912dab0e6e8ef9a7caa56` |
| Vol 3 Part 4: PCH Display Registers [DevIBX] | `intel-prm-ironlake/IHD_OS_Vol_3_Part4_BJS.pdf` | 790,067 | `26eef29c6235d9c05d00b6aec7c525d48d4c5b8f4a68b5c912a74563bf3e309d` |
| Vol 4 Part 1: Subsystem and Cores – Shared Functions | `intel-prm-ironlake/IHD_OS_Vol_4_Part1_BJS.pdf` | 1,969,326 | `c5e9159bab60149ef47341c892f935888a6fe64ceca660ce2e1f233ae9210f93` |
| Vol 4 Part 2: Message Gateway, URB, Video Motion, and ISA | `intel-prm-ironlake/IHD_OS_Vol_4_Part2_BJS.pdf` | 1,505,120 | `157d6d91ad0fbf210aa56497d76d38ab33c22bbd482437f7ac6896461e646837` |

## 4. Chipset, CPU and firmware-interface documents — `reference/intel-chipset/`

| Title | Local path | Source URL | Size | SHA256 | Lic. | Why it matters |
|---|---|---|---|---|---|---|
| Mobile Intel 4 Series Express Chipset Family Datasheet, doc 320122-006, June 2009 | `intel-chipset/320122-006_mobile-4-series-chipset-datasheet.pdf` | https://vgamuseum.info/images/doc/chipset/intel_mobile_gl40_gs45_gm45.pdf (third-party mirror) | 3,381,122 | `e95e79f0f3fcaaa3234fba9344ab27057633a5d31993217d67d62818df3c77c9` | L-INTEL | GMCH device 2 PCI config space, stolen memory / GTT sizing (GGC, MSAC), render clock per SKU, DVMT limits: fixes the memory heap sizes the driver can advertise. |
| Same datasheet, doc 320122-002, August 2008 (Intel-hosted original, older revision) | `intel-chipset/320122_mobile-4-series-chipset-datasheet_intel-2008.pdf` | https://web.archive.org/web/20081031083806id_/http://www.intel.com:80/Assets/PDF/datasheet/320122.pdf | 3,459,127 | `6220f5270d6ddba8994550cd98eaf45ff04c19b7c8ef7795dc173582c72494a3` | L-INTEL | Provenance check for the third-party -006 copy (same document number, from intel.com). |
| Mobile Intel 4 Series (G)MCH Specification Update, doc 320123-013, Feb 2010 | `intel-chipset/320123-013_mobile-4-series-gmch-spec-update.pdf` | https://web.archive.org/web/20220817023549id_/https://www.intel.com/content/dam/doc/specification-update/mobile-4-express-chipset-family-graphics-memory-controller-hub-specification-update.pdf | 149,104 | `fd95b3393df041b28f635519cbb8ac075c4bd97fdfb138ac07de7fdd0feceda2` | L-INTEL | GMCH errata and stepping IDs; check for graphics errata before blaming driver bugs. |
| Intel I/O Controller Hub 9 (ICH9) Family Datasheet (incl. ICH9M / ICH9M-SFF), August 2008 | `intel-chipset/316972_ich9-family-datasheet.pdf` | https://web.archive.org/web/20220120114411id_/http://www.intel.com/content/dam/doc/datasheet/io-controller-hub-9-datasheet.pdf | 5,051,709 | `886596d9a479c0c7c800076434a3cdb670a056ddb2573806cf7275175dc59e3e` | L-INTEL | Southbridge of the X200; low relevance to 3D, kept for platform completeness (power states, timers). Document number 316972 is taken from the older Intel URL of the same title, not read from this PDF: UNVERIFIED. |
| Core 2 Duo / Solo / Extreme Mobile Processor on 45-nm Process Datasheet (for Mobile 4 Series platforms), doc 320120-004, March 2009 | `intel-chipset/320120-004_core2-duo-mobile-45nm-datasheet.pdf` | https://web.archive.org/web/20160629153915id_/http://www.intel.com/content/dam/www/public/us/en/documents/datasheets/core2-duo-mobile-45nm-datasheet.pdf | 2,165,221 | `cdb11519034de072ab9dc8b2f8115b43d99197e74ac8354a3a762abab2297df8` | L-INTEL | CPU side: instruction-set level (SSE4.1 on Penryn) for the CPU paths of the driver, thermal/power limits. Text lists SL9400/SU9400 SKUs; the string "L9400" was **not** found, so coverage of the X200s L9400 by this document is UNVERIFIED. |
| Core 2 Mobile 45-nm Specification Update, doc 320121 | `intel-chipset/320121_core2-mobile-45nm-spec-update.pdf` | https://web.archive.org/web/20120306135449id_/http://download.intel.com/design/mobile/specupdt/320121.pdf | 658,058 | `9da4dbac70ed19edb5cd92e969bcdbaaf4a4a57996f42e47ba637b4dabd688ae` | L-INTEL | CPU errata; low relevance. |
| Mobile Intel GM45, GS45 and GL40 Express Chipsets for Embedded Computing – Product Brief | `intel-chipset/gm45-gs45-gl40-embedded-product-brief.pdf` | https://web.archive.org/web/20230628133457id_/https://www.mouser.com/datasheet/2/612/mobile-gm45-intel-gs45-gl40-express-chipsets-brief-257542.pdf (distributor copy) | 182,526 | `3ef5a91652ce5936c205b940cfd6c1577e5d900f1ed59dd28676cd1770c171e3` | L-INTEL | Closest thing found to a GMA 4500MHD product brief: marketing-level feature list to compare against the PRM (contents beyond the first page not reviewed). |
| Intel Integrated Graphics Device OpRegion Specification, rev 1.0, 1 Oct 2008 | `intel-chipset/acpi_igd_opregion_spec_rev1.0.pdf` | https://web.archive.org/web/20200423010953id_/https://01.org/sites/default/files/documentation/acpi_igd_opregion_spec_0.pdf | 789,140 | `b7b3e89c6151e92e35cfe520078cfda3ee7b2a16ebe84f8aacc925ee3d9cbfc5` | L-OPREGION | ACPI OpRegion / VBT container layout; i915's job on Linux, relevant only to the Windows 7 question. |

## 5. Lenovo ThinkPad X200 — `reference/lenovo-x200/`

| Title | Local path | Source URL | Size | SHA256 | Lic. | Why it matters |
|---|---|---|---|---|---|---|
| Hardware Maintenance Manual: ThinkPad X200, X200s, X200si, X201, X201i, X201s (Tenth Edition, April 2012; 43Y6632) | `lenovo-x200/43y6632_09_x200_x200s_x201_hmm.pdf` | https://download.lenovo.com/ibmdl/pub/pc/pccbbs/mobiles_pdf/43y6632_09.pdf | 15,298,554 | `17a9d6db8230859dd9b4ea2d9f6027b1aaca80fead420e7909459f61fdf61d2b` | L-LENOVO | Machine types, FRU list, panel variants (resolution of the X200s panels), service procedures for the test machine. |

Schematics (not downloaded, by design): no official public schematic or schematic index for the X200 was found. Third-party sites list leaked ODM schematics for this family (a web search surfaced an elektrotanya.com listing titled "LENOVO THINKPAD X201 X201I WISTRON MOCHA-3 REV -2 SCH"); these are confidential ODM documents and are not collected here. The ODM board codename of the X200 itself is UNVERIFIED. Board-level facts that are public are in the coreboot/libreboot pages listed in section 8.

## 6. Khronos — `reference/khronos/`

| Title | Local path | Source URL | Size | SHA256 | Lic. | Why it matters |
|---|---|---|---|---|---|---|
| Vulkan 1.1.127 – A Specification (core only), 2019-11-04 | `khronos/vkspec-1.1.127-core.pdf` | https://web.archive.org/web/20191105141524id_/https://www.khronos.org/registry/vulkan/specs/1.1/pdf/vkspec.pdf | 5,661,269 | `8f9c811203ef68bd17605204ceee15f05316ad59b3056475cc1a93196573901b` | L-KHR | The target: core 1.1 required features, limits and formats, as published while 1.1 was current. |
| Vulkan 1.1.136 – A Specification (with all registered Vulkan extensions), 2020-03-24 | `khronos/vkspec-1.1.136-all-extensions.pdf` | https://web.archive.org/web/20200404084828id_/https://www.khronos.org/registry/vulkan/specs/1.1-extensions/pdf/vkspec.pdf | 12,913,716 | `9bf3fe3c4bde8ac7a161b4063613bb8181ed16ba0440586a45fa142303e82d55` | L-KHR | 1.1 with extensions (WSI/swapchain, etc.) that a usable driver must also expose. |
| SPIR-V Specification 1.3, Revision 7, Unified (HTML) | `khronos/SPIRV-1.3-rev7-unified.html` | https://web.archive.org/web/20190430051352id_/https://www.khronos.org/registry/spir-v/specs/unified1/SPIRV.html | 1,310,925 | `8917d47c2d56b5e87373a828e79ab3fb3aa552614b323e4308e592aaf8ea9799` | L-KHR | Shader IR version the task brief associates with Vulkan 1.1 (the "1.1 requires SPIR-V 1.3" statement itself was not re-checked against the spec text here: UNVERIFIED). |
| SPIR-V Specification 1.5, Revision 2, Unified (PDF), 2019-12-16 | `khronos/SPIRV-1.5-rev2-unified.pdf` | https://web.archive.org/web/20200301215844id_/https://www.khronos.org/registry/spir-v/specs/unified1/SPIRV.pdf | 858,519 | `deea9df929d56da5a9e89da608a2bb0e3c5628492b6418bf9778edfb62e70ffb` | L-KHR | PDF form of the unified spec (superset of 1.3, marks the version each feature needs); no archived PDF of a 1.3 revision was found. |
| SPIR-V Extended Instructions for GLSL (GLSL.std.450), version 1.00 rev 5, 2017-12-26 | `khronos/GLSL.std.450-1.00-rev5.pdf` | https://registry.khronos.org/SPIR-V/specs/1.0/GLSL.std.450.pdf | 133,014 | `5e0e217af3125f4c862b544818f16fdbb65d9090b93c48361958b47c4914fd5c` | L-KHR | Extended math instruction set every shader uses; each op must lower to Gen4 EU instructions or the extended-math shared function. |
| Vulkan CTS README, tag `vulkan-cts-1.1.6.3` | `khronos/vulkan-cts-1.1.6.3-README.md` | https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/vulkan-cts-1.1.6.3/external/vulkancts/README.md | 16,738 | `0d4b61866c4dba4d36d0d18fb624732673548e9e78328a4ba39ac8c127680cb5` | L-APACHE | Conformance submission and run procedure for a 1.1-era CTS. |
| Vulkan CTS mustpass list `mustpass/master/vk-default.txt`, tag `vulkan-cts-1.1.6.3` | `khronos/vulkan-cts-1.1.6.3-mustpass-vk-default.txt` | https://raw.githubusercontent.com/KhronosGroup/VK-GL-CTS/vulkan-cts-1.1.6.3/external/vulkancts/mustpass/master/vk-default.txt | 59,952,435 | `009149a690c227728a551830a7067a3676a4cadc2584f8cbbee525e575405336` | L-APACHE | The concrete list of dEQP-VK cases a conformant implementation must pass: the measurable definition of "implements Vulkan 1.1". |

Notes:
- `https://registry.khronos.org/vulkan/specs/1.1/pdf/vkspec.pdf` and `.../1.1-extensions/pdf/vkspec.pdf` now answer HTTP 301 to `.../specs/latest/pdf/vkspec.pdf` (Vulkan 1.4.369 on 2026-11-22), hence the pinned Wayback snapshots.
- Which CTS tag is the last one accepted for 1.1 submissions was not determined: UNVERIFIED. `vulkan-cts-1.1.6.3` was chosen because the tag and both files exist.

## 7. Misc — `reference/misc/`

| Title | Local path | Source URL | Size | SHA256 | Lic. | Why it matters |
|---|---|---|---|---|---|---|
| Intel G45 Express Chipset Product Brief (desktop sibling, doc 319946 per URL) | `misc/319946_g45-express-chipset-product-brief.pdf` | https://web.archive.org/web/20131126073234id_/http://www.intel.com/assets/pdf/prodbrief/319946.pdf | 895,317 | `0db261cf900a83fa8acad0eef901fc7aaf278478b41fd98826cd8115c9d84293` | L-INTEL | Desktop G45 (GMA X4500HD) feature claims; same graphics generation as GM45. |

## 7a. Supplied locally (found on the Wayback Machine by the repo owner, 2026-11-22)

These four files were added by hand; their exact source URLs were not recorded, so
`scripts/fetch-reference.ps1` does not re-download them. Five other files supplied at the same
time were byte-identical to entries above and were not copied.

| Title | Local path (under `reference/`) | Size | SHA256 | Why it matters |
|---|---|---|---|---|
| Intel 4 Series Chipset Family Datasheet (desktop Q45/Q43/B43/G45/G43/G41), doc 319970-007, March 2010, 604 pages | `intel-chipset/319970-007_4-series-chipset-family-datasheet_desktop.pdf` | 3,278,814 | `7f9e6cfd72bf8a12b476ffc5c2b58938102bb6cd3813b294efeb13a9989936ba` | Desktop sibling of the GM45 GMCH: same graphics core, so its device 2 register descriptions cross-check the mobile datasheet. |
| Intel Core 2 Duo Processor and GM45 Express Chipset Development Kit User's Manual, doc 320276-001, July 2008, 82 pages | `intel-chipset/320276-001_core2-duo-gm45-devkit-users-manual.pdf` | 2,742,588 | `9ee0a89529ec199bd5a7e394ea6bb284b168ca0bb5d58aeb26b40b50f35600b4` | Board-level manual for Intel's GM45 reference board; its "Related Documents" list names further GM45 documents by number. No graphics programming content. |
| Mobile Intel GM45, GS45 and GL40 Express Chipsets for Embedded Computing, product brief, 4 pages (Intel-hosted copy) | `intel-chipset/gm45-gs45-gl40-embedded-product-brief_intel.pdf` | 205,705 | `e0a2eb3908b1a023cca1916a0e08f78250375e93ce78be20dd20b9878b060d05` | Differs from the distributor copy already listed; names GMA 4500MHD as the GM45 graphics core. |
| SPIR-V Specification 1.6, Revision 8, Unified, 441 pages | `khronos/SPIRV-1.6-rev8-unified.pdf` | 1,613,163 | `7c3f7a33bfa507bff00640e3f50066d165d2cd2b0067bfcab6c8ed1c2150e302` | Unified spec: covers 1.3 (what Vulkan 1.1 requires) and marks the version each feature needs; section 2.18 is the memory model relevant to `VK_KHR_vulkan_memory_model`. Supersedes the 1.5 PDF as the working copy. |

## 8. Links only (not downloaded)

Each URL returned HTTP 200 with the expected page title on 2026-11-22 unless marked otherwise.

Mesa / driver history
- Dave Airlie, "crocus: gallium for the gen4-7 generation" (April 2021): https://airlied.blogspot.com/2021/04/crocus-gallium-for-gen4-7-generation.html
- crocus merge request "crocus: initial gallium driver for Intel gfx 4-7" (number from search results; page is behind a bot check for curl, content not re-read): https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/11146
- Mesa "Platforms and Drivers": https://docs.mesa3d.org/systems.html
- Mesa ANV driver docs (modern Intel Vulkan driver, for structure): https://docs.mesa3d.org/drivers/anv.html
- There is no crocus or i965 page under `docs/drivers/` in the local Mesa checkout (`third_party/mesa/docs/drivers/`), and https://docs.mesa3d.org/drivers/crocus.html is 404. The source is the documentation: `third_party/mesa/src/gallium/drivers/crocus`, `third_party/mesa/src/intel/compiler/elk`, `third_party/mesa/src/intel/vulkan_hasvk`.
- GM45 PCI ID in Mesa: `third_party/mesa/include/pci_ids/crocus_pci_ids.h:8` (`CHIPSET(0x2a42, g4x, "CTG", "Mobile Intel® GM45 Express Chipset")`).
- Phoronix forum thread, crocus merged for Mesa 21.2: https://www.phoronix.com/forums/forum/linux-graphics-x-org-drivers/intel-linux/1261936-intel-gallium3d-driver-merged-into-mesa-21-2-for-gen4-through-haswell-graphics (from search results, not re-fetched)

PRM publication history
- Phoronix, "Intel Drops A Load Of G45 Programming Documentation": https://www.phoronix.com/review/intel_g45_dump
- xorg list, "Intel(r) G45 Programmer's Reference Manual" (April 2009): https://lists.freedesktop.org/archives/xorg/2009-April/044988.html
- LWN item on the G45 PRM release: https://lwn.net/Articles/328883/
- x.org PRM archive root (all generations): https://www.x.org/docs/intel/
- Intel "Graphics for Linux developer reference, G45 chipset" (HTTP 403 to curl; URL from search results): https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/g45-chipset.html

Generation tables and hardware pages
- Wikipedia, List of Intel graphics processing units: https://en.wikipedia.org/wiki/List_of_Intel_graphics_processing_units
- ThinkWiki, Intel GMA 4500MHD: https://www.thinkwiki.org/wiki/Intel_GMA_4500MHD
- ThinkWiki, X200 and X200s categories: https://www.thinkwiki.org/wiki/Category:X200 , https://www.thinkwiki.org/wiki/Category:X200s
- coreboot, "Lenovo X200 / T400 / T500 / X301 / X61 common": https://doc.coreboot.org/mainboard/lenovo/gm45_gm965_series.html
- Libreboot, X200 / X200s / X200 Tablet: https://libreboot.org/docs/install/x200.html
- Intel ARK, 82GM45 (HTTP 403 to curl; URL from search results): https://ark.intel.com/products/35134

Kernel side (i915 / GEM / GTT)
- Kernel documentation, drm/i915: https://www.kernel.org/doc/html/latest/gpu/i915.html
- Daniel Vetter, "i915/GEM Crashcourse: Overview": https://blog.ffwll.ch/2013/01/i915gem-crashcourse-overview.html
- Ben Widawsky, "The Global GTT [Part 1]": https://bwidawsk.net/blog/2014/6/the-global-gtt-part-1/
- VBT layout as implemented by the kernel (no public Intel VBT specification was found): https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/i915/display/intel_vbt_defs.h

Developer blogs (index pages only; no specific gen4 architecture post was identified and verified in this pass)
- Keith Packard: https://keithp.com/blogs/
- Ian Romanick: https://www.paranormal-entertainment.com/idr/blog/
- Eric Anholt (page returned 200, title not confirmed): https://anholt.github.io/twivc4/
- Kenneth Graunke: https://whitecape.org/ did not respond (see below).
- Jason Ekstrand: https://www.jlekstrand.net/jason/blog/ returned 404 (see below).

Khronos
- Vulkan registry: https://registry.khronos.org/vulkan/
- Conformant products (Vulkan): https://www.khronos.org/conformance/adopters/conformant-products/vulkan
- Vulkan hardware database (HTTP 403 to curl; not verified): https://vulkan.gpuinfo.org/

## 9. Not found / dead links

| Wanted | Result |
|---|---|
| G45 PRM supplements (media, VC-1, AVC, SDVO/HDMI) | Not found. The x.org G45 directory holds only the 5 volumes above; a web search turned up no separate supplement. Media decode is irrelevant to the Vulkan driver. |
| Intel-hosted current copy of the 320122 chipset datasheet | `https://www.intel.com/Assets/PDF/datasheet/320122.pdf` and every other intel.com URL tried answer HTTP 403 to curl. Used: third-party mirror of rev -006 plus Wayback copy of Intel's own rev -002. No Wayback capture of `download.intel.com/design/chipsets/datashts/320122.pdf`. |
| Dedicated "GMA 4500MHD" product brief | Not found. Substitutes: GM45/GS45/GL40 embedded brief (section 4) and the desktop G45 brief (section 7). |
| Datasheet explicitly covering the Core 2 Duo L9400 | Not confirmed. 320120-004 lists SL9400/SU9400; "L9400" does not appear in its text. No Wayback capture found for `download.intel.com/design/mobile/datashts/320120.pdf` or `.../320390.pdf` (the 320390 number was a guess). |
| Intel VBT specification | No public document found; the OpRegion spec (section 4) plus the kernel header (section 8) are the available references. |
| SPIR-V 1.3 as PDF | `https://registry.khronos.org/SPIR-V/specs/1.3/SPIRV.pdf` is 404 (no such directory). Only an HTML capture of 1.3 rev 7 was found; the earliest archived unified PDF found is 1.5 rev 2. |
| Current Vulkan 1.1 spec on registry.khronos.org | Redirects to the latest (1.4) spec; Wayback snapshots used. |
| "Vulkan 1.1 conformance/mustpass info page" as a single page | No such single page identified; the CTS README and the mustpass list from a 1.1 CTS tag were saved instead. `mustpass/1.1.6/vk-default.txt` does not exist at that tag (404); the list lives in `mustpass/master/`. |
| X200 schematics index | No official one exists publicly; leaked ODM schematics deliberately not downloaded. |
| Mesa i965 / crocus documentation page | None exists in current Mesa docs (404 / absent from the checkout). |
| Kenneth Graunke blog (whitecape.org) | No response (connection failed). |
| Jason Ekstrand blog (jlekstrand.net/jason/blog/) | HTTP 404. |
| GitHub API / Wayback CDX listings | Several index queries returned empty or 504; file discovery for those hosts relied on direct URL probes, so further captures may exist. |

## 10. Recommended reading order for a driver author

1. `third_party/mesa/src/gallium/drivers/crocus` and `third_party/mesa/src/intel/compiler/elk` alongside the PRM: working code for this exact hardware (`g4x`, PCI 0x2a42).
2. G45 Vol 1a ch.1–2 (conventions, device tags such as [DevCTG]) then ch.4 (command formats and map) and ch.6 (memory objects, surface formats, ring buffers).
3. G45 Vol 1b ch.3–5 (MI commands, memory addressing and tiling, command-stream programming model, hardware status).
4. G45 Vol 2 ch.2 (3D pipeline overview, vertex data, pipeline synchronisation), then ch.3 VF, ch.4 VS, ch.7 SF, ch.8 WM, ch.9 pixel pipeline; ch.5 GS last.
5. G45 Vol 4 ch.2 (subsystem, EUs, thread dispatch, messages), ch.4 (sampler), ch.5 (data port / render cache), then the EU instruction-set chapters.
6. Vulkan 1.1.127 core spec: required features, limits and format tables, read against what steps 2–5 show the hardware can do; then the CTS mustpass list for the measurable target.
7. 965/G35 volumes and Ironlake Vol 2 Part 1 / Vol 4 only as cross-references when the G45 text is ambiguous.
8. Chipset datasheet 320122 (graphics device 2 configuration registers, memory sizing) and the 320123 spec update when dealing with memory heaps or suspected hardware errata.
