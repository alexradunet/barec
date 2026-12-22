# Releasing barec

barec is released as source, a tag on a commit of `main` whose CI passed, and as static Linux binaries for x86_64 and
arm64. [The release workflow](../.github/workflows/release.yml) builds those from the tag, in Alpine, with
[release_build.sh](../.github/scripts/release_build.sh). It also runs, without publishing anything, when a push to a
branch changes one of these two files.

The binaries contain GNU readline, so they are distributed under the GPL, version 3. Each archive carries the licenses of
the libraries in it, and a `-sources` archive the source of the GPL and LGPL ones: publish the two together.

## Checklist

1. The version is in one place, `BAREC_VERSION` in `src/barec.h`. Raise it in its own pull request.
2. Update [CHANGELOG.md](../CHANGELOG.md) in the same pull request (ordinary pull requests leave it alone).
3. Once it is merged and CI is green on that commit, tag it and push the tag:

   ```bash
   git tag -a vX.Y.Z -m "barec X.Y.Z"
   git push origin vX.Y.Z
   ```

4. Check that a clean install of the tag works:

   ```bash
   BAREC_REF=vX.Y.Z PREFIX="$(mktemp -d)" sh install.sh
   ```

   `install.sh` downloads branches by name; for a tag it needs `git` to be installed.

5. The tag also starts the release workflow, which makes a draft release with the binaries, their sources and
   `SHA256SUMS`. Write its notes on GitHub from the changelog entry and publish it. Until then nobody else sees it.
