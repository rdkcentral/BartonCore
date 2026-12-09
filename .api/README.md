# ABI baseline

`libBartonCore.abi` is the [libabigail](https://sourceware.org/libabigail/) `abidw` XML dump of `libBartonCore.so` built from the most recent release tag. `scripts/quality/abi.sh` compares the current build against it with `abidiff` and reports `BLOCKED: no baseline` while the file is absent.

## Regenerating the baseline

From this branch's checkout, on the host (not inside a container; `dockerw` refuses to nest). Older release tags have no CMake presets, so build the tag with its own `build.sh`, then dump the library with this branch's builder image, which provides `abidw`:

```sh
git worktree add ../abi-baseline <release-tag>
(cd ../abi-baseline && ./dockerw ./build.sh)
./dockerw bash -c 'mkdir -p .api && abidw --headers-dir ../abi-baseline/api/c/public \
    --out-file .api/libBartonCore.abi ../abi-baseline/build/core/libBartonCore.so'
git worktree remove ../abi-baseline
```

`dockerw` mounts `$HOME`, so the sibling worktree is visible from the container as long as it lives under your home directory. Commit the resulting `.api/libBartonCore.abi` on the branch being reviewed, and regenerate it after every release.
