# SantientPHP Repository Rules

## Release Versioning and Git Tagging

- **No Automatic Tags on Sub-Versions:** Never create or push a `git tag` for patch/sub-version releases where the patch component is non-zero (`v0.X.Y` with `Y > 0`, such as `0.3.2`, `0.3.3`, `0.4.1`), unless the user explicitly asks for that specific tag in the current request.
- **Push Patch Updates to `main`:** For sub-version updates, bump `VERSION`, `editors/vscode/package.json`, and release docs as needed, commit, push to `main`, and verify CI checks without creating a tag or triggering a GitHub Release.
- **Tag Milestone / Major Releases Only:** Only create and push annotated release tags (`git tag -a v0.X.0 ...` or `vX.0.0`, such as `v0.4.0`, `v0.5.0`, `v1.0.0`) when releasing a major or minor milestone (`0.X.0` / `X.0.0`), and only after all CI checks pass.
