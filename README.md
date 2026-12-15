# mml1-nds

Port nativo de **Mega Man Legends 1** para **Nintendo DS original (NTR, 4 MB de RAM, ARM946E-S @ 67 MHz)**, projetado para rodar via **flashcard Slot-1 (DLDI FatFs)** ou **ROM única (NitroFS)** a partir do projeto decompilado [`ch3mic4l/mega_man_legends_1_decompiled`](https://github.com/ch3mic4l/mega_man_legends_1_decompiled) (`upstream/mml1`).

> **Aviso legal:** Este repositório não contém ROMs, ISOs, arquivos de jogo ou SDK proprietário da Sony. Você precisa fornecer sua própria cópia legal de *Mega Man Legends (USA)* (`SLUS-00603`). Consulte [LEGAL.md](LEGAL.md).

---

## Destaques da Arquitetura (DS Clássico — 4 MB RAM)

* **Zero dependência de DSi (16 MB):** Todo o runtime, código principal (`main`) e overlays dinâmicos cabem em **2,710.1 KiB de pico** dentro dos **4,048 KiB utilizáveis** do DS original (**1,337.9 KiB de folga**).
* **Overlays dinâmicos em `.dsl` (`dlopen` BlocksDS):** Os 44 overlays originais do PS1 (`st00`..`st1e`, `shl_02`..`shl_0d`, `support`) são compilados em Thumb ARMv5TE e convertidos via `dsltool` em bibliotecas dinâmicas carregadas sob demanda do cartão SD (`fat:/mml1/ovl/<id>.dsl`, com fallback em `nitro:/ovl/`).
* **GPU PS1 -> Hardware 3D GX do DS ([`src/nds/gpu_nds.c`](src/nds/gpu_nds.c)):** Sem espelho de VRAM de 1 MiB na RAM principal. Os bancos `VRAM_A..D` (`512 KiB`) formam um cache LRU de `16` TPages de `32 KiB`, `VRAM_E` (`64 KiB`) armazena até `128` CLUTs e `VRAM_H` (`32 KiB`) exibe o console/telemetria na tela inferior.
* **GTE em DTCM/ITCM ([`src/nds/gte_nds.c`](src/nds/gte_nds.c)):** Aritmética inteira bit-a-bit fiel ao modelo do projeto upstream colocada na TCM de latência zero do ARM9 (o código do jogo praticamente não usa ponto flutuante).
* **Armazenamento para Flashcard ([`src/nds/cd_nds.c`](src/nds/cd_nds.c) + [`tools/pack_disc_nds.py`](tools/pack_disc_nds.py)):** Suporta imagens brutas `MML.bin` (2352 bytes/setor) ou o pacote `mml1_ds.pak` v1 (Mode 2 Form 1 de 2048 B com omissão de setores nulos + setores XA/Form 2 completos de 2352 B), via `fat:/` ou `nitro:/`.
* **Memory Card no SD ([`src/nds/card_nds.c`](src/nds/card_nds.c)):** Persiste automaticamente o Memory Card Slot 1 PS1 (`128 KiB`) em `fat:/mml1/slot1.mcd`.

---

## Uso de Memória Medido (`make memreport`)

Valores medidos com BlocksDS v2.0.2 (`arm-none-eabi-gcc`, `-O2 -mthumb -mcpu=arm946e-s+nofp`):

| Região / Módulo | Tamanho |
|---|---|
| `arm9.elf` base (`.text + .rodata + .data + .bss`) | `486,844 B` (`475.4 KiB`) |
| `.ps1arena` (`NOLOAD`: 2 MiB `ps1ram` + guarda) | `2,101,248 B` (`2,052.0 KiB`) |
| **Total estático `arm9.elf` em EWRAM** | **`2,588,092 B` (`2,527.4 KiB`)** |
| ITCM / DTCM | `6,344 B` / `3,104 B` |
| Maior stage (`st05.dsl`) em RAM | `146,008 B` (`142.6 KiB`) |
| Maior arma (`shl_09.dsl`) em RAM | `3,276 B` (`3.2 KiB`) |
| `support.dsl` em RAM | `13,220 B` (`12.9 KiB`) |
| Overhead estimado de heap/runtime/card `.dsl` | `24,576 B` (`24.0 KiB`) |
| **Pico com os 3 slots de overlay ativos** | **`2,775,172 B` (`2,710.1 KiB`) / `3,750 KiB` teto** |
| **Folga livre na RAM do DS original (4,048 KiB)** | **`1,369,980 B` (`1,337.9 KiB`)** |

---

## Pré-requisitos

* **Git** (para clonar com `--recurse-submodules`)
* **Python 3.10+** e `gcc` do host (para geradores de símbolos e testes de host)
* **Docker** (usa automaticamente a imagem `skylyrac/blocksds:slim-v2.0.2` via [`tools/blocksds.sh`](tools/blocksds.sh)) **ou** **BlocksDS v2.0.2** instalado localmente com `$BLOCKSDS` configurado
* *(Opcional, para testar/depurar no PC)* **DeSmuME** (`desmume` ou `desmume-cli`) e `chdman` (caso sua imagem de disco esteja em `.chd`)

---

## Como Compilar e Testar

```bash
git clone --recurse-submodules https://github.com/Constellarw/mml1-nds.git
cd mml1-nds

# Compila arm9.elf, todos os 44 .dsl, gera build/nds/mml1_nds.nds e mede a RAM:
make clean && make memreport

# Executa os testes unitários no host (símbolos, equivalência GTE, round-trip do .pak):
make host-test
```

Sem um disco conectado, `build/nds/mml1_nds.nds` inicia no **menu interativo de diagnóstico** na tela inferior enquanto renderiza uma cena 3D PS1 OT -> GX na tela superior, com autotestes integrados (Censo de RAM, carga/troca/descarga dinâmica `.dsl`, corrotinas ARM9, matemática GTE e detecção SD/NitroFS).

---

## Como Preparar o Jogo (a partir da sua cópia `SLUS-00603`)

Com sua cópia legal de *Mega Man Legends (USA)* (`SLUS-00603`, em `.cue`/`.bin` ou `.chd`):

### Opção 1: Para Flashcard (R4 / Wood / Ace3DS+ / TWiLightMenu++ no microSD)

```bash
python3 tools/pack_disc_nds.py --input /caminho/para/MegaManLegends_USA.cue --out-dir dist/sd_card
```

Copie **todo o conteúdo** de `dist/sd_card/` para a **raiz do cartão microSD**:

```text
/
├── mml1_nds.nds          (sem patch DLDI fixo; o flashcard aplica auto-DLDI)
└── mml1/
    ├── mml1_ds.pak       (~464 MiB — ou MML.bin bruto de 2352 bytes/setor)
    ├── slot1.mcd         (criado automaticamente no primeiro save)
    └── ovl/
        ├── st00.dsl ... st1e.dsl
        ├── shl_02.dsl ... shl_0d.dsl
        └── support.dsl
```

### Opção 2: ROM Única Tudo-em-Um via NitroFS (~468 MB, para emuladores sem SD virtual)

Para rodar em emuladores que não montam DLDI FAT (ex.: Delta iOS, sem cartão virtual), gere uma única `.nds` embutindo `mml1_ds.pak` e os 44 `.dsl` dentro do NitroFS:

```bash
make nds-nitrofs PAK=dist/sd_card/mml1/mml1_ds.pak OUT=dist/mml1_nds_allinone.nds
```

---

## Como Testar e Depurar no DeSmuME

O script [`tools/run_desmume.sh`](tools/run_desmume.sh) inicia o emulador em modo **Nintendo DS original (`--console-type=fat --cpu-mode=0 --3d-engine=1`)**, aplicando automaticamente `r4tf.dldi` em uma cópia temporária quando `--sd-dir` for passado:

```bash
# Modo diagnóstico (sem disco):
./tools/run_desmume.sh

# Testar boot real com os dados em dist/sd_card/:
./tools/run_desmume.sh --sd-dir dist/sd_card --fast --no-sound

# Depurar com GDB stub ARM9 na porta 20000:
./tools/run_desmume.sh --sd-dir dist/sd_card --gdb 20000 --no-sound
```

### Controles e Atalhos

* **A / B / X / Y** = Circle / Cross / Triangle / Square
* **L / R** = L1 / R1 | **Touchscreen Esquerda / Direita** = L2 / R2
* **`SELECT + B`** (durante o jogo) = oculta/exibe o painel de telemetria ao vivo (`VB`, `FR`, `Poly`, `Tex`, `GP0`, `Heap`, `OVL`) na tela inferior
* **Segurar `SELECT` no boot** = força a abertura do menu de diagnóstico mesmo com `mml1_ds.pak` presente

---

## Estrutura do Projeto

```text
src/nds/                  Camada nativa ARM9/BlocksDS (GPU GX, GTE TCM, DLDI CD/PAK, overlays .dsl, pad, corrotinas)
upstream/mml1/            Submódulo decompilado (ch3mic4l/mega_man_legends_1_decompiled) — mantido intocado
tools/configure_nds.py    Gera build/nds/rules.mk varrendo upstream/mml1 e overlays.us.yaml
tools/nds_syms.py         Gera tabela R4, stubs de funções não-decompiladas, exports DSL e manifesto dos 44 overlays
tools/pack_disc_nds.py    Empacota Track 1 (.cue/.bin/.chd) em mml1_ds.pak + valida SHA-1 do ROCK_NEO.EXE
tools/memreport.py        Relatório de uso de EWRAM/ITCM/DTCM vs limite de 4 MB do DS original
tools/blocksds.sh         Wrapper local/Docker para BlocksDS v2.0.2
tools/run_desmume.sh      Atalho de execução e debug (DLDI R4 + GDB) no DeSmuME
tests/                    Testes de unidade (símbolos, equivalência GTE vs referência, round-trip do .pak)
docs/ARCHITECTURE.md      Detalhes técnicos do port ARM9, linker script .ps1arena e pipeline GP0 -> GX
.github/workflows/build.yml  CI no GitHub Actions validando build limpo + memreport + host-test
```

---

## Estado Atual e Próximos Passos

* **Validado:** compilação limpa em NTR 4 MB (`2,710.1 KiB` pico), todos os 44 `.dsl` carregando dinamicamente, testes de host (`test_nds_syms`, `test_gte_equiv`, `test_pak_roundtrip`), cena 3D + menu diagnóstico no DeSmuME, e boot real via R4 FAT montando `fat:/mml1/mml1_ds.pak`, validando `ROCK_NEO.EXE` e entrando em `Game_run_frame_loop` com uploads de textura e `Heap` estável.
* **Limitações atuais:** áudio SPU está em stub (Fase 1); renderização de gameplay avançado e otimizações de tempo real ainda estão em desenvolvimento ativo.
