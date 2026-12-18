# Releasing barec

barec is released as source: a tag on a commit of `main` whose CI passed. There are no binary packages yet.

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

5. Write the release notes on GitHub from the changelog entry.
