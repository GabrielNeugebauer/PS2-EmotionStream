# source this file to use the toolchain in .toolchain/ps2dev
_root="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
export PS2DEV="${PS2DEV:-$_root/.toolchain/ps2dev}"
export PS2SDK="$PS2DEV/ps2sdk"
export PATH="$PS2DEV/ee/bin:$PS2DEV/iop/bin:$PS2SDK/bin:$PATH"
unset _root
