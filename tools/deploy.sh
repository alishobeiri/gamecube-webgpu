#!/bin/sh
# Publishes the site: copies exactly the files the page needs into _deploy/ (the Vercel project
# folder, git-ignored; it keeps its own vercel.json and .vercel link) and deploys to production.
# usage: tools/deploy.sh            (from a checkout of the commit to publish)
set -e
cd "$(dirname "$0")/.."
D=_deploy
[ -f "$D/vercel.json" ] || { echo "no $D/vercel.json: link the Vercel project first" >&2; exit 1; }
cp index.html LICENSE "$D/"
mkdir -p "$D/audio" && cp audio/audio.js audio/audio-worklet.js "$D/audio/"
rsync -a --delete --exclude 'models/gamecube/preview.html' web/ "$D/web/"
rsync -a --delete testrom/ "$D/testrom/"
rsync -a --delete games/ "$D/games/"
(cd "$D" && vercel deploy --prod --yes)
