# Release notes annotation scheme (proposal)

## Purpose

OpenZFS release notes currently list every change in a single flat
sequence. A reader deciding whether to upgrade a production storage
system has to reconstruct, unaided, which entries are new features,
which are routine fixes, and which are fixes for bugs that could have
lost or corrupted their data. This proposal asks the release process
to do that grouping once, at release time, when the knowledge is
cheapest to apply.

## The scheme

Every change in a release is placed in exactly one of four classes:

1. **Feature** - a new user-visible capability, a new command, option
   or property, a new functional behaviour, or new platform support
   (for example, support for a newer Linux kernel).
2. **Bugfix** - a correction to existing behaviour, annotated with the
   severity of the bug being fixed (below).
3. **Infra** - test-suite (ZTS), CI, build, packaging, documentation
   and licence changes. These are real work, but they are neither
   product features nor product bugfixes, and they are held in a
   separate appendix so the product classes stay meaningful.
4. Nothing is silently dropped: bullets in the raw change list that
   belong to a single pull request are grouped into one entry, exact
   duplicate bullets are deduplicated, and the published counts must
   reconcile - the sum of the class counts equals the number of unique
   changes, which equals the deduplicated bullet count after grouping.

## Bugfix severity annotations

Severity describes the bug that was fixed, not the fix.

- **Known dangerous** - the bug could plausibly cause data loss or
  corruption, wrong data read back, an encryption or integrity
  failure, a panic or crash (including use-after-free, double free,
  NULL dereference, out-of-bounds access), a deadlock, hang or
  livelock, pool or filesystem unavailability, or an unsafe operation
  being permitted.
- **Known harmless** - the bug could not touch data integrity or
  availability: display or accounting errors with no on-disk
  consequence, userland tool error paths, assertion-only failures
  where the underlying behaviour was correct, and similar.
- **Unclassified** - the change itself does not establish severity
  either way. This class is a load-bearing part of the scheme: an
  entry is never guessed into dangerous or harmless to make the
  unclassified count smaller. An honest unclassified is worth more
  than a confident guess, because operators will act on the dangerous
  list.

Each dangerous entry carries a one-line statement of what the bug
risked. Other classes need only the change title and its PR number.

## Worked example

`zfs-2.4.5-grouping.md`, in this directory, applies the scheme to the
zfs-2.4.5 release: 206 bullets in the published change list, 171
unique changes after grouping and deduplication - 10 features, 41
bugfixes known dangerous, 13 known harmless, 25 unclassified, and 82
infra and housekeeping entries. The example is the specification of
the method as much as this document is: grouping by PR, deduplication,
reconciliation, and unclassified left unclassified.

## What is being asked

That future release notes be published with this grouping applied, or
with whatever refinement of it the release managers prefer. If the
maintainers would rather the scheme live somewhere else (the wiki, the
documentation tree, or not at all), moving or dropping it costs the
author nothing. The worked example stands on its own either way.
