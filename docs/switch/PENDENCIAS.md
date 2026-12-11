# Pendências (11/12/2026)

O que ainda falta ou está errado, do mais visível ao menos. O diário de cada investigação está em
[PROGRESSO_2026-10-20.md](PROGRESSO_2026-10-20.md).

Regra do projeto: nada derivado do jogo é distribuído. O repositório leva código e ferramentas; quem baixar gera tudo
(código do jogo, boot-linked.bin, caches de shader) a partir da própria cópia do jogo.

## Alto (experiência ruim, mas jogável)

1. **Câmera na luta com Poseidon** (POS400): às vezes se afasta ou anda para o lado. Candidata: a correção de ritmo do
   passo do GOW3rehooked (45eeda3, StepFrame: um quadro de passo enquanto a folga do relógio cabe na fila), ainda não
   portada.
2. **Música sobreposta no fim da luta com Poseidon**: o loop da área anterior (POS350) e o da luta não fecham e a
   música final toca por cima. O sistema de som acusa "SCREAM Error: cause 11" (o som não acha o marcador para onde
   devia pular) a partir do loop do POS350. Em investigação.
3. **Desempenho em cenas pesadas**: a maior parte do jogo segura 30 FPS; lutas na cidade de Olímpia ficam em 26–28 e
   cenas com muitos efeitos (a vista de Hades) caem para uns 20. O limite costuma ser a thread de GPU (custo por draw).
4. **Shaders sem o cache do [Y]**: cada efeito novo trava um pouco na primeira vez que aparece. Com o cache, o contrato
   de variantes prevê ~99% dos programas; o resto (formato do stream de algumas malhas, modos mistos de passe) ainda
   compila durante o jogo.

## Médio

5. Programas do EBOOT (passes de pós-processamento) fora do pré-carregamento: a ferramenta só acha código nos WADs.
6. Estalos de áudio ocasionais nas lutas.
7. Parede do baú vista de longe, feixe de água, saias pulando.
8. No menu principal, os relâmpagos da tempestade deixam manchas brancas no rosto do Kratos por alguns quadros
   (luz por vértice saturada); nenhuma opção do renderizador muda isso.
9. Corte de câmera nas cutscenes com passo variável (GOW3rehooked ac5499e).
10. Resolução dinâmica abaixo de 540p quebrada (fica desligada).
11. Cães do HDS600 morrendo ao nascer (GOW3rehooked ea3b6af): conferir se acontece aqui.
12. Arredondamento da lente de Hera (portado do GOW3rehooked): ainda não testado no console.
13. Devolução de memória do pool de nível (A276): desligada por padrão desde que derrubou o jogo ao carregar o OLY230.
    Sem ela o jogo roda sessões longas sem crash, mas a memória usada cresce entre as fases. Liga com
    `sdmc:/switch/gow3/devolver_on`.
14. Ajudantes de compilação (A258): desligados por padrão desde que congelaram o jogo ~27 s num teste de estresse.
    Ligam com `sdmc:/switch/gow3/dk_burst` (1 ou 2).

## Baixo / depois

15. Divisão do lock do HLE (item 4 do plano de CPU).
16. PGO de novo.
17. Cache DKSH comprimido com dicionário (~6x menor no SD).
18. Nativos f_0x1fcab0 / f_0x1fc7c0.
19. Degamma por view sRGB em vez de no shader, tirando o bit da especialização (reduz variantes; exige um cache novo).

## Resolvido desde a lista de 03/12

- [Y] completo no console: o crash do rpmalloc (id de thread lido de um registrador que o Switch não preenche) foi
  corrigido (A303); o console não entra mais em repouso durante o [Y] (A305).
- Gerador da cópia do jogo ao SD num comando, em contêiner, com janela e no Windows (`gerar.py`); a geração do zero
  reproduz o código testado (`scripts/referencia.json`).
- WADs compactados com LZ4 no PC, na geração do pacote (A306): 23,1 → 14,7 GB.
- Vídeos bônus opcionais, com aviso na tela quando faltam (A304).
- Opção de Brilho funcionando (A297).
- Rosto do Kratos "borbulhando" nos closes da introdução (A299).
- Higiene do repositório: sem caminhos pessoais nem o IP do console; avisos de licença.
