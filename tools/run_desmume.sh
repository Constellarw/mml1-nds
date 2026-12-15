#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

ROM=""
SD_DIR=""
GDB_PORT=""
FAST=0
NO_SOUND=0

usage() {
    cat <<'EOF'
Uso: ./tools/run_desmume.sh [opcoes]

Executa o port MML1-NDS em modo Original Nintendo DS (fat, 4 MB RAM, Interpreter).

Opcoes:
  --rom <arquivo.nds>   Caminho da ROM .nds (padrao: <sd-dir>/mml1_nds.nds ou build/nds/mml1_nds.nds)
  --sd-dir <pasta>      Diretorio raiz do microSD virtual (contendo mml1/mml1_ds.pak e mml1/ovl/*.dsl)
  --gdb <porta>         Habilita GDB stub ARM9 na porta informada (--arm9gdb=<porta>)
  --fast                Desabilita limitador de 60fps (--disable-limiter)
  --no-sound            Desabilita emulacao de som (--disable-sound)
  -h, --help            Mostra esta ajuda
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --rom)
            ROM="$2"
            shift 2
            ;;
        --sd-dir)
            SD_DIR="$2"
            shift 2
            ;;
        --gdb)
            GDB_PORT="$2"
            shift 2
            ;;
        --fast)
            FAST=1
            shift
            ;;
        --no-sound)
            NO_SOUND=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Opcao desconhecida: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

DESMUME_BIN=""
for cand in desmume-cli desmume /usr/games/desmume-cli /usr/games/desmume; do
    if command -v "$cand" >/dev/null 2>&1; then
        DESMUME_BIN="$(command -v "$cand")"
        break
    elif [ -x "$cand" ]; then
        DESMUME_BIN="$cand"
        break
    fi
done

if [ -z "${DESMUME_BIN}" ]; then
    echo "erro: desmume / desmume-cli nao encontrado no PATH nem em /usr/games." >&2
    exit 1
fi

if [ -z "${ROM}" ]; then
    if [ -n "${SD_DIR}" ] && [ -f "${SD_DIR}/mml1_nds.nds" ]; then
        ROM="${SD_DIR}/mml1_nds.nds"
    else
        ROM="${REPO_ROOT}/build/nds/mml1_nds.nds"
    fi
fi

if [ ! -f "${ROM}" ]; then
    echo "erro: ROM nao encontrada: ${ROM} (rode 'make nds' primeiro)" >&2
    exit 1
fi

EXTRA_ARGS=()
TMP_IN_REPO=""
TMP_ROM=""

cleanup() {
    if [ -n "${TMP_IN_REPO}" ] && [ -f "${TMP_IN_REPO}" ]; then
        rm -f "${TMP_IN_REPO}"
    fi
    if [ -n "${TMP_ROM}" ] && [ -f "${TMP_ROM}" ]; then
        rm -f "${TMP_ROM}"
    fi
}
trap cleanup EXIT

RUN_ROM="${ROM}"
if [ -n "${SD_DIR}" ]; then
    if [ ! -d "${SD_DIR}" ]; then
        echo "erro: --sd-dir nao existe: ${SD_DIR}" >&2
        exit 1
    fi
    mkdir -p "${REPO_ROOT}/build/nds"
    TMP_IN_REPO="${REPO_ROOT}/build/nds/.tmp_r4_$$.nds"
    TMP_ROM="/tmp/mml1_r4_run_$$.nds"
    cp "${ROM}" "${TMP_IN_REPO}"
    "${REPO_ROOT}/tools/blocksds.sh" bash -c \
        '"$BLOCKSDS/tools/dldipatch/dldipatch" patch "$BLOCKSDS/sys/dldi_r4/r4tf.dldi" "build/nds/.tmp_r4_'"$$"'.nds"'
    mv "${TMP_IN_REPO}" "${TMP_ROM}"
    TMP_IN_REPO=""
    RUN_ROM="${TMP_ROM}"
    EXTRA_ARGS+=("--slot1=R4" "--slot1-fat-dir=${SD_DIR}")
fi

if [ "${FAST}" -eq 1 ]; then
    EXTRA_ARGS+=("--disable-limiter")
fi
if [ "${NO_SOUND}" -eq 1 ]; then
    EXTRA_ARGS+=("--disable-sound")
fi
if [ -n "${GDB_PORT}" ]; then
    EXTRA_ARGS+=("--arm9gdb=${GDB_PORT}")
fi

exec "${DESMUME_BIN}" \
    --console-type=fat \
    --cpu-mode=0 \
    --3d-engine=1 \
    "${EXTRA_ARGS[@]}" \
    "${RUN_ROM}"
