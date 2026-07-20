# HD-EPIC subset and access policy

## Non-negotiable rules

The complete HD-EPIC dataset is neither required nor permitted as an automatic
project setup step. This repository contains no credentials, license-acceptance
automation, participant archives, or access-control bypass.

Use only the [official HD-EPIC site](https://hd-epic.github.io/site/), repositories
linked there, and the [official downloader](https://github.com/hd-epic/hd-epic-downloader).
Complete registration, authentication, license acceptance, and manual approval
yourself before accessing restricted files.

The official site lists bulk categories ranging from gigabytes to terabytes
(for example, the complete MP4 set is over 100 GB and the VRS category is over
1 TB). Those are intentionally outside this application's setup workflow.
Check the official page for current sizes rather than relying on copied values.

## Minimal target

Choose one short reference episode first. Acquire only what that interval needs:

- relevant annotation/metadata records;
- one selected egocentric video or officially supported small subset;
- one short extracted primary-video segment;
- relevant masks and gaze/sound records; and
- at most the corresponding short audio/media assets.

Do not request an entire participant archive as a shortcut.

## Guarded acquisition workflow

1. Select identifiers and a short time range from metadata.
2. Identify each official file URL or manual-download item.
3. Record expected size from official metadata or an authenticated HEAD/stat
   request when possible.
4. Set a maximum download size explicitly. Absence of a limit is an error.
5. Refuse a known `Content-Length` above the limit before transferring a body.
6. Stream into a temporary `.part` file, count bytes, and abort if the observed
   size exceeds the limit.
7. Verify an official checksum when available, then atomically rename the file.
8. Store raw inputs and caches outside the Git worktree.
9. Extract only the chosen interval and validate the processed episode.

A redirect must not silently switch to an unapproved host. Authentication tokens
must come from an external credential mechanism and never appear in URLs, logs,
manifests, example commands, or committed configuration.

The current `DownloadSizeGuard` performs no network transfer. It fail-closes on
an unknown expected size and rejects an expected size or `Content-Length` above
the configured limit. The streaming/temporary-file checks above are requirements
for any future transfer wrapper, not a claim that one exists here. The guard
also does not grant permission: an authorized official source and accepted
license are still required.

After installing the local processor, check one known size without accessing
the network:

```bash
hd-epic-processor check-download-size \
  --label selected-video-file \
  --expected 240MiB \
  --max 512MiB
```

Always pass `--max` in acquisition records even though the CLI has a conservative
default, so the chosen limit remains visible and reproducible.

## Local storage and manual fallback

Keep originals outside the repository, for example:

```text
/mnt/data/hd-epic-minimal/raw/
/mnt/data/hd-epic-minimal/cache/
/mnt/data/hd-epic-minimal/episodes/
```

Pass explicit paths to the processor. The generated episode copies or extracts
every application asset, so its manifest never depends on a raw-data path.

If the official service requires interactive access, download the smallest
approved file manually outside Git and point the processor to it. If access is
not granted, stop: do not scrape mirrors or invent an alternate endpoint. Use a
synthetic mock episode, which exercises the six input types and carries explicit
synthetic provenance.

The root `.gitignore` excludes common data/cache names as defense in depth, but
it is not a data-loss prevention system. Inspect `git status` before committing.

## Publication and sharing

A processed episode can still contain copyrighted or restricted pixels, audio,
or annotations. Processing does not make it redistributable. Review current
HD-EPIC terms and every asset's provenance before sharing an episode. The mock
episode is the appropriate portable test artifact when rights are uncertain.
