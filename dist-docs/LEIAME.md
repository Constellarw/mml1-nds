# Mega Man Legends para Nintendo DS (port homebrew)

Este pacote roda **Mega Man Legends (PS1, versão americana SLUS-00603)** no Nintendo DS original
(também funciona em DS Lite, DSi e 3DS em modo DS) a partir de um flashcard.

**O jogo em si NÃO vem neste pacote.** Você precisa usar os dados do **seu próprio disco** do jogo.

## Conteúdo do pacote

```
mml1_nds.nds              o programa (vai na raiz do cartão ou em qualquer pasta)
mml1/ovl/*.dsl, *.fix     módulos do jogo (obrigatórios, na pasta mml1/ovl da raiz do cartão)
ferramentas/pack_disc_nds.py   conversor do seu disco para o formato do DS
LEIAME.md                 este arquivo
```

## 1. Preparar os dados do seu disco

Você precisa de uma imagem do **seu** disco americano (SLUS-00603) em `.cue/.bin` (ou `.chd`).
Só a primeira trilha (Track 1, dados) é usada.

**Opção A (recomendada, ocupa menos espaço):** gere o arquivo `mml1_ds.pak` com Python 3 no PC:

```
python3 ferramentas/pack_disc_nds.py --input "Mega Man Legends (USA).cue" --out-dir saida --ovl-dir mml1/ovl --nds-rom mml1_nds.nds
```

O script confere se o disco é a versão certa (SHA-1 do ROCK_NEO.EXE) e cria `saida/mml1/mml1_ds.pak`.
Para `.chd`, é preciso ter o `chdman` (mame-tools) instalado.

**Opção B (sem Python):** copie o arquivo da Track 1 (`... (Track 1).bin`, 2352 bytes por setor) para o
cartão com o nome `mml1/MML.bin`.

## 2. Montar o cartão microSD do flashcard

O cartão deve ficar assim (pasta `mml1` na **raiz** do cartão):

```
/mml1_nds.nds
/mml1/mml1_ds.pak        (ou /mml1/MML.bin)
/mml1/ovl/*.dsl e *.fix   (todos os 88 arquivos)
/mml1/slot1.mcd          (criado automaticamente: seu memory card)
```

O flashcard precisa ter suporte a DLDI (R4, Acekard, DSTT, Ace3DS+, TWiLight Menu++ etc.; a maioria
faz o patch DLDI automaticamente). Abra `mml1_nds.nds` pelo menu do flashcard.

Se a tela inferior mostrar o menu de diagnóstico dizendo que não achou o disco, confira o nome e a
pasta do `mml1_ds.pak`/`MML.bin`.

## 3. Controles

| DS | PS1 | No jogo |
|---|---|---|
| Direcional | Direcional | andar / correr |
| B | X (Cross) | pular / confirmar |
| Y | Quadrado | atirar (buster) |
| A | Círculo | arma especial / cancelar |
| X | Triângulo | ação / falar / menus |
| L / R | L1 / R1 | girar para os lados |
| SELECT + R (segurar) | R2 | travar a mira (lock-on: anda de lado em vez de girar) |
| SELECT + L | L2 | |
| SELECT sozinho (apertar e soltar) | SELECT | |
| Tocar a metade direita / esquerda da tela de toque (alternativa) | R2 / L2 | mesmo que SELECT+R / SELECT+L |
| START | START | menu / pausar |
| SELECT | SELECT | |
| SELECT + B | | mostra/oculta estatísticas (FPS, memória) na tela inferior |
| Segurar SELECT ao ligar | | abre o menu de diagnóstico |

## 4. Saves

O jogo salva no memory card virtual **`/mml1/slot1.mcd`** no cartão (formato de memory card de PS1,
128 KB). Salve normalmente pelo jogo (falando com a Data). Para fazer backup, copie esse arquivo.

## Limitações conhecidas

* Velocidade: no DS original a taxa de quadros nas áreas 3D fica em torno de 9 a 13 quadros por
  segundo (corredores das ruínas ~12, lutas ~8 a 9; menus e telas fixas ~30). O jogo compensa os
  quadros lentos, mas em cenas pesadas pode rodar um pouco abaixo da velocidade normal (~90%).
* Transparências (fogo, explosões, efeitos) são aproximadas: o hardware do DS não faz a mistura de
  cores aditiva do PS1.
* Em cenas muito carregadas, algum polígono pode faltar por um quadro.
* Som: o eco/reverberação do PS1 não é emulado, então trechos calmos das músicas ficam em silêncio
  total entre as notas.
