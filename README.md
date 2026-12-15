# mml1-nds

Port nativo de **Mega Man Legends 1** para **Nintendo DS original (NTR, 4 MB de RAM, ARM946E-S @ 67 MHz)**, projetado para rodar via **flashcard Slot-1 (DLDI FatFs + NitroFS)** a partir do projeto decompilado [`ch3mic4l/mega_man_legends_1_decompiled`](https://github.com/ch3mic4l/mega_man_legends_1_decompiled) (`upstream/mml1`).

> **Aviso legal:** Este repositório não contém ROMs, ISOs, arquivos de jogo ou SDK proprietário da Sony. Você precisa fornecer sua própria cópia legal de *Mega Man Legends (USA)* (`SLUS-00603`). Consulte [LEGAL.md](LEGAL.md).

---

## Destaques da Arquitetura (DS Clássico — 4 MB RAM)

* **Zero dependência de DSi (16 MB):** Todo o runtime, código principal (`main`) e overlays dinâmicos cabem em **2,709.1 KiB de pico** dentro dos **4,048 KiB utilizáveis** do DS original (**1,338.9 KiB de folga**).
* **Overlays dinâmicos em `.dsl` (`dlopen` BlocksDS):** Os 44 overlays originais do PS1 (`st00`..`st1e`, `shl_02`..`shl_0d`, `support`) são compilados em Thumb ARMv5TE e convertidos via `dsltool` em bibliotecas dinâmicas carregadas sob demanda do cartão SD (`fat:/mml1/ovl/<id>.dsl`, com fallback em `nitro:/ovl/`).
* **GPU PS1 -> Hardware 3D GX do DS (`src/nds/gpu_nds.c`):** Sem espelho de VRAM de 1 MiB na RAM principal. Os bancos `VRAM_A..D` (`512 KiB`) formam um cache LRU de `16` TPages de `32 KiB`, `VRAM_E` (`64 KiB`) armazena até `128` CLUTs e `VRAM_H` (`32 KiB`) exibe o console/diagnóstico na tela inferior.
* **GTE em DTCM/ITCM (`src/nds/gte_nds.c`):** Aritmética inteira bit-a-bit fiel ao modelo do projeto upstream colocada na TCM de latência zero do ARM9 (o código do jogo praticamente não usa ponto flutuante).
* **Armazenamento para Flashcard (`src/nds/cd_nds.c` + `tools/pack_disc_nds.py`):** Suporta tanto imagens brutas `MML.bin` (2352 bytes/setor) quanto arquivos compactos `mml1_ds.pak` v1 (Mode 2 Form 1 de 2048 B com omissão de setores nulos + setores XA/Form 2 completos de 2352 B).
* **Memory Card no SD (`src/nds/card_nds.c`):** Persiste automaticamente o Memory Card Slot 1 PS1 (`128 KiB`) em `fat:/mml1/slot1.mcd`.

---

## Uso de Memória Medido (`make memreport`)

Valores medidos com BlocksDS v2.0.2 (`arm-none-eabi-gcc`, `-O2 -mthumb -mcpu=arm946e-s+nofp`):

| Região / Módulo | Tamanho |
|---|---|
| `arm9.elf` base (`.text + .rodata + .data + .bss`) | `485,820 B` (`474.4 KiB`) |
| `.ps1arena` (`NOLOAD`: 2 MiB `ps1ram` + guarda) | `2,101,248 B` (`2,052.0 KiB`) |
| **Total estático `arm9.elf` em EWRAM** | **`2,587,068 B` (`2,526.4 KiB`)** |
| ITCM / DTCM | `6,344 B` / `3,104 B` |
| Maior stage (`st05.dsl`) em RAM | `146,008 B` (`142.6 KiB`) |
| Maior arma (`shl_09.dsl`) em RAM | `3,276 B` (`3.2 KiB`) |
| `support.dsl` em RAM | `13,220 B` (`12.9 KiB`) |
| Overhead estimado de heap/runtime/card `.dsl` | `24,576 B` (`24.0 KiB`) |
| **Pico com os 3 slots de overlay ativos** | **`2,774,148 B` (`2,709.1 KiB`) / `3,750 KiB` teto** |
| **Folga livre na RAM do DS original (4,048 KiB)** | **`1,371,004 B` (`1,338.9 KiB`)** |

---

## Como Compilar

Requer Python 3.10+ e Docker (ou BlocksDS v2.0.2 instalado localmente via `$BLOCKSDS`):

```bash
git clone --recurse-submodules https://github.com/Constellarw/mml1-nds.git
cd mml1-nds

# Compila arm9.elf, todos os 44 .dsl, gera build/nds/mml1_nds.nds e mede a RAM:
make memreport

# Executa os testes unitários no host (símbolos, round-trip do .pak, equivalência GTE):
make host-test
```

Sem um disco conectado, `build/nds/mml1_nds.nds` inicia no **menu interativo de diagnóstico** na tela inferior enquanto renderiza uma cena 3D PS1 OT -> GX na tela superior, com autotestes integrados (Censo de RAM, carga/troca/descarga dinâmica `.dsl`, corrotinas ARM9, matemática GTE e detecção SD/NitroFS).

---

## Preparando o Cartão SD do Flashcard

Quando tiver sua cópia US (`SLUS-00603`, `.cue`/`.bin` ou `.chd`), gere o pacote pronto para o cartão microSD:

```bash
python3 tools/pack_disc_nds.py --input /caminho/para/MegaManLegends_USA.cue --out-dir dist/sd_card
```

Copie o conteúdo de `dist/sd_card/` para a raiz do cartão microSD do flashcard:

```text
/
├── mml1_nds.nds
└── mml1/
    ├── mml1_ds.pak        (ou MML.bin bruto de 2352 bytes/setor)
    ├── slot1.mcd          (criado automaticamente no primeiro save)
    └── ovl/
        ├── st00.dsl ... st1e.dsl
        ├── shl_02.dsl ... shl_0d.dsl
        └── support.dsl
```

* Dica: segure **`SELECT`** durante o boot para abrir o menu de diagnóstico mesmo com `mml1_ds.pak` presente.
* Controles: **A/B/X/Y** = Circle/Cross/Triangle/Square, **L/R** = L1/R1, **Touch Esquerda/Direita** = L2/R2.
