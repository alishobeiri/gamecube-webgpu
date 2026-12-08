#!/bin/sh
# Publishes the site: copies exactly the files the page needs into _deploy/ (the Vercel project
# folder, git-ignored; it keeps its own vercel.json and .vercel link) and deploys to production.
# usage: tools/deploy.sh            (from a checkout of the commit to publish)
set -e
cd "$(dirname "$0")/.."
D=_deploy
[ -f "$D/vercel.json" ] || { echo "no $D/vercel.json: link the Vercel project first" >&2; exit 1; }
# Stamp only a clean set of published sources, not a mix of uncommitted files and a Git SHA.
status=$(git status --porcelain --untracked-files=all -- index.html LICENSE audio/audio.js audio/audio-worklet.js web testrom games)
[ -z "$status" ] || {
  echo "Commit changes to the published files before deploying" >&2; exit 1;
}
commit=$(git rev-parse --verify HEAD)
short=$(git rev-parse --short=10 HEAD)
sed -e "s|id=\"build-id\" href=\"https://github.com/alishobeiri/gamecube-webgpu\" title=\"Source for this build\">Local build|id=\"build-id\" href=\"https://github.com/alishobeiri/gamecube-webgpu/commit/$commit\" title=\"Source for this build\">Build $short|" \
    -e "s|/blob/main/CHANGELOG.md|/blob/$commit/CHANGELOG.md|" index.html > "$D/index.html"
grep -Fq "/commit/$commit" "$D/index.html"
cp LICENSE "$D/"
mkdir -p "$D/audio" && cp audio/audio.js audio/audio-worklet.js "$D/audio/"
rsync -a --delete --exclude 'models/gamecube/preview.html' web/ "$D/web/"
rsync -a --delete testrom/ "$D/testrom/"
rsync -a --delete games/ "$D/games/"
(cd "$D" && vercel deploy --prod --yes)
