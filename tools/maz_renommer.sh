#!/bin/bash
# Change le nom du logiciel partout (nom provisoire : « MaZ Mix »).
# Utilisation :  tools/maz_renommer.sh "Nouveau Nom"
set -e
cd "$(dirname "$0")/.."
NOUVEAU="$1"
[ -z "$NOUVEAU" ] && { echo "Utilisation : $0 \"Nouveau Nom\""; exit 1; }
ID=$(echo "$NOUVEAU" | tr '[:upper:]' '[:lower:]' | tr -cd 'a-z0-9')
for f in CMakeLists.txt src/util/versionstore.cpp src/dialog/dlgabout.cpp MAZ-MIX-LISEZMOI.md \
         .github/workflows/maz-mix.yml res/controllers/Pioneer-DJM-S11-MaZ.midi.xml \
         res/controllers/Pioneer-DJM-S11-MaZ-scripts.js res/skins/MaZ/skin.xml; do
  sed -i.bak "s/MaZ Mix/$NOUVEAU/g" "$f" && rm -f "$f.bak"
done
sed -i.bak "s/fr\.mgacreation\.mazmix/fr.mgacreation.$ID/" CMakeLists.txt && rm -f CMakeLists.txt.bak
echo "Nom changé en « $NOUVEAU ». Pense aussi à refaire l'icône si besoin (res/osx/application.icns)."
