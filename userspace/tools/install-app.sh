#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Installs a launcher and menu entry for each packaging/gc573-NAME.desktop
# whose app/gc573_NAME.py exists. Runs as the desktop user; the apps run from
# this checkout as that user, never as root.
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
bin="$HOME/.local/bin"
apps="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$bin" "$apps"
installed=()
for entry in "$project"/packaging/gc573-*.desktop; do
    [[ -f $entry ]] || continue
    app=${entry##*/gc573-}
    app=${app%.desktop}
    [[ $app =~ ^[a-z][a-z0-9]*$ && -f $project/app/gc573_$app.py ]] || continue
    # The launchers stay valid when the repository path contains spaces.
    printf '#!/usr/bin/env bash\nexec python3 %q "$@"\n' "$project/app/gc573_${app}.py" > "$bin/gc573-$app"
    chmod 0755 "$bin/gc573-$app"
    python3 - "$entry" "$apps/gc573-$app.desktop" "$bin/gc573-$app" "$app" <<'PY'
from pathlib import Path
import sys
source, target, exe, app = sys.argv[1:]
Path(target).write_text(Path(source).read_text().replace('Exec=gc573-' + app, 'Exec="' + exe.replace('\\','\\\\').replace('"','\\"') + '"'))
PY
    installed+=("$(sed -n 's/^Name=//p' "$entry" | head -n 1)")
done
((${#installed[@]})) || { echo 'No apps found to install.' >&2; exit 1; }
names=$(printf '%s, ' "${installed[@]}")
printf 'Installed in your application menu: %s\n' "${names%, }"
