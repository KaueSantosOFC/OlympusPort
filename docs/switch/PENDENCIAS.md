# Pendências (15/12/2026)

O que ainda falta ou está errado, do mais visível ao menos. O diário de cada investigação está em
[PROGRESSO_2026-10-20.md](PROGRESSO_2026-10-20.md).

Regra do projeto: nada derivado do jogo é distribuído. O repositório leva código e ferramentas; quem baixar gera tudo
(código do jogo, boot-linked.bin, caches de shader) a partir da própria cópia do jogo.

## Alto (experiência ruim, mas jogável)

1. **Câmera na luta com Poseidon** (POS400): às vezes se afasta ou anda para o lado. A correção de ritmo do passo do
   GOW3rehooked (45eeda3) não muda nada aqui (nossos quadros ficam em ~2 vblanks); o problema parece vir dos picos de
   GPU.
2. **Música sobreposta ou que não termina**: jogadores relatam em vários pontos do jogo. Nos logs, o arquivo do loop
   de uma área e o da música que o substitui ficam abertos juntos até a fase seguinte (no Poseidon, POS40001L e
   POS40002E). O log agora diz quanto cada música é lida a cada 10 s (linhas `[MUSICA]`): um loop que continua sendo
   lido junto com o substituto é música sobreposta. O "SCREAM Error: cause 11" dos logs antigos não é a causa: vem de
   um som do próprio jogo feito para tocar só às vezes (um sorteio), e acontece igual no PS4.
3. **Desempenho em cenas pesadas**: a maior parte do jogo segura 30 FPS; lutas na cidade de Olímpia ficam em 26–28 e
   cenas com muitos efeitos (a vista de Hades) caem para uns 20. Nas lutas o limite é a CPU da thread de GPU (gravar
   cada draw custa ~13–16 µs; medido com o `gpuperfil`), não a GPU. O próximo passo grande é dividir a gravação dos
   draws entre threads.
4. **Shaders sem o cache do [Y]**: cada efeito novo trava um pouco na primeira vez que aparece. Com o cache, o contrato
   de variantes prevê ~99% dos programas; o resto (formato do stream de algumas malhas, modos mistos de passe) ainda
   compila durante o jogo.
5. **Arquivo do jogo faltando deixa o símbolo de carregamento girando para sempre**
   ([issue #3](https://github.com/KaueSantosOFC/OlympusPort/issues/3), perseguição ao Hermes): na cópia do jogador
   faltava `EXEC/WAD/PS4_LE/R_W_SOUL2.WAD` (arquivos baixados prontos, não gerados da própria cópia), e o jogo espera
   o arquivo sem fim. Falta avisar na tela qual arquivo não foi achado.
6. **Crash na sequência do medo do Kratos** (perto do fim do jogo)
   ([issue #4](https://github.com/KaueSantosOFC/OlympusPort/issues/4)): esperando o log e o save.

## Médio

7. Programas do EBOOT (passes de pós-processamento) fora do pré-carregamento: a ferramenta só acha código nos WADs.
8. Estalos de áudio ocasionais nas lutas.
9. Parede do baú vista de longe, feixe de água, saias pulando.
10. No menu principal, os relâmpagos da tempestade deixam manchas brancas no rosto do Kratos por alguns quadros
    (luz por vértice saturada); nenhuma opção do renderizador muda isso.
11. Resolução dinâmica abaixo de 540p quebrada (fica desligada).
12. Devolução de memória do pool de nível (A276): desligada por padrão desde que derrubou o jogo ao carregar o OLY230.
    Sem ela o jogo roda sessões longas sem crash, mas a memória usada cresce entre as fases. Liga com
    `sdmc:/switch/gow3/devolver_on`.
13. Ajudantes de compilação (A258): desligados por padrão desde que congelaram o jogo ~27 s num teste de estresse.
    Ligam com `sdmc:/switch/gow3/dk_burst` (1 ou 2).

## Baixo / depois

14. Divisão do lock do HLE (item 4 do plano de CPU).
15. PGO de novo.
16. Cache DKSH comprimido com dicionário (~6x menor no SD).
17. Nativos f_0x1fcab0 / f_0x1fc7c0.
18. Degamma por view sRGB em vez de no shader, tirando o bit da especialização (reduz variantes; exige um cache novo).
19. Do renut_nx_ultimate_base: geração de quadros LSFG no deko3d (custa GPU; seria uma opção desligada) e vídeos em
    H.265 (menos espaço no SD).
20. Arredondamento da lente de Hera (portado do GOW3rehooked): em todas as versões publicadas, e o save da issue #2
    (no Skorpius) já passou do jardim de Hera; provavelmente funciona, falta ver no console.

## Resolvido desde a lista de 11/12

- Travamento na luta do Skorpius com "ERRO NA GPU (fila em erro)"
  ([issue #2](https://github.com/KaueSantosOFC/OlympusPort/issues/2)): o `dkCmdBufBindVtxBuffers` do deko3d 0.5.0
  reserva 5 palavras por buffer e escreve 6; com 3 buffers no fim de um bloco de comandos, as últimas eram
  sobrescritas antes de a GPU lê-las. Os buffers de vértices agora são ligados um por chamada (A318, v0.1.3-alpha).
- Menu de pausa do jogo no [−] (o clique na metade direita do touchpad do PS4) (A311, v0.1.2-alpha).
- Sombra de contato em blocos nas lutas com Hélios e com os ciclopes (GOW3rehooked a44bf95) (A311).
- Cães do HDS600 morrendo ao nascer (GOW3rehooked ea3b6af) (A312).
- Chute carregado disparando sozinho acima de 30 FPS (GOW3rehooked 733863d) (A312).
- Corte de câmera nas cutscenes com passo variável: um quadro com a câmera entre os dois planos e sem sombra
  (GOW3rehooked ac5499e) (A319).
- Ferramenta de tempo de GPU por shader (`gpuperfil`) e relatório do erro da GPU com tipo, endereço e trilha dos draws
  (A313, A317).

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
