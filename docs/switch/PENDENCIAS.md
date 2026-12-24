# Pendências (24/12/2026)

O que ainda falta ou está errado, do mais visível ao menos. O diário de cada investigação está em
[PROGRESSO_2026-10-20.md](PROGRESSO_2026-10-20.md).

Regra do projeto: nada derivado do jogo é distribuído. O repositório leva código e ferramentas; quem baixar gera tudo
(código do jogo, boot-linked.bin, caches de shader) a partir da própria cópia do jogo.

## Alto (experiência ruim, mas jogável)

1. **Câmera na luta com Poseidon** (POS400): às vezes se afasta ou anda para o lado. A correção de ritmo do passo do
   GOW3rehooked (45eeda3) não muda nada aqui (nossos quadros ficam em ~2 vblanks); o problema parece vir dos picos de
   GPU.
2. **Música sobreposta** (corrigida em A322, falta a confirmação dos jogadores): o controle de música do jogo lia,
   sem trava, um contador que a thread de som zera e reconta a cada passada; lido no meio, dava 0, o controle
   "esquecia" a música que ainda tocava, e nada mais a parava (nem a cena, nem a música seguinte). Reproduzido sempre
   no console alargando essa janela; com a correção (`switch/source/som_contador.c`) não acontece mais. O caso do
   loop e do final da área fechando juntos (POS05003L com POS05004E; POS40001L com POS40002E) deve ser o mesmo.
   O "SCREAM Error: cause 11" dos logs antigos não é a causa: vem de um som do próprio jogo feito para tocar só às
   vezes (um sorteio), igual no PS4.
   Outro caminho para o mesmo sintoma, achado pelo GOW3rehooked (0f352fd, as issues #154 e #161 deles): uma troca
   de música feita enquanto o emissor está inativo, ou um emissor destruído, deixava a voz antiga sem ninguém para
   pará-la; `switch/source/som_emissor.c` para essas vozes com a função do próprio jogo (A359).
3. **Desempenho em cenas pesadas**: a maior parte do jogo segura 30 FPS; lutas na cidade de Olímpia ficavam em 26–28
   (a do começo agora chega a ~30) e cenas com muitos efeitos (a vista de Hades) caem para uns 20. Nas lutas o limite é
   a CPU da thread de GPU (gravar cada draw custa ~13–16 µs; medido com o `gpuperfil`), não a GPU. Dividir a gravação
   entre threads não compensa (na luta não sobra núcleo livre); o caminho foi cortar trabalho de cada draw: A363–A365
   (cortes pequenos, buscas adiantadas na memória e a cópia para o anel de upload numa passada) +5,8% na luta
   (28,3 → 30,0 FPS na build pública). A325 (memória do jogo em páginas de 2 MB) deu +3,8% numa cena parada limitada pela CPU, e A367
   (o código do NRO também em blocos de 2 MB) +0,9%;
   A331 (o host ocioso acordado sem segurar a trava do HLE) +1,4% na caverna e +0,4 a +4% na luta. O giro curto na
   trava disputada ("tspin 5") deu +1% na caverna; falta medir na luta antes de virar padrão. No código traduzido:
   A334 (embaralhamentos como duas permutações) +0,4%, A336 (o spill sem zerar a metade de cima) +0,5 a +1,0% e A337
   (as chamadas sem o rip e com um contador só) +1,4% e A338 (os imports puros mais chamados direto dos registros)
   +1,5%, todos na caverna; o código do jogo ficou 9% menor. Na thread de GPU: A342 (o estágio de pixel mantém as
   ligações quando só ele se repete, "psrapido") +1,4% e A343 (o programa do draw anterior sem a busca e a
   especialização, "progrep") +2,3%, na luta. Na GPU, onde ela é o limite (o Reino de Hades): A344/A348 (os pixel
   shaders na ordem em que usam os valores; o desfoque da profundidade de campo 4,5 → 1,2 ms) cerca de -3,5 ms de GPU
   por quadro, e A346 (o laço de luzes lendo cada luz pelo índice do laço) +4,9%.
4. **Shaders sem o cache do [Y]**: cada efeito novo trava um pouco na primeira vez que aparece. Com o cache, o contrato
   de variantes prevê ~99% dos programas; o resto (formato do stream de algumas malhas, modos mistos de passe) ainda
   compila durante o jogo. Desde a A355 o [Y] também verifica as luzes por objeto e compila os VS rápidos delas, que
   antes eram feitos na primeira vez que cada programa aparecia numa área.
5. **Crash na sequência do medo do Kratos** (corrigido em A323, v0.1.5-alpha; falta a confirmação do jogador)
   ([issue #4](https://github.com/KaueSantosOFC/OlympusPort/issues/4)): o tecido dos personagens é simulado num job
   das threads de trabalho que o jogo dispara e só espera mais tarde no quadro. Quando um objeto com tecido era
   destruído antes de o job rodar (no PS4 ele começa em microssegundos; aqui espera na fila até ~1,5 ms), o job lia o
   tecido já liberado: na Pandora o jogo fechava sempre, e em outros pontos aparecia como crash no alocador. Agora
   destruir um objeto ou um tecido espera os jobs de tecido pendentes.

## Médio

6. Programas do EBOOT (passes de pós-processamento) fora do pré-carregamento: a ferramenta só acha código nos WADs.
7. Estalos de áudio ocasionais nas lutas.
8. Parede do baú vista de longe, feixe de água, saias pulando.
9. No menu principal, os relâmpagos da tempestade deixam manchas brancas no rosto do Kratos por alguns quadros
   (luz por vértice saturada); nenhuma opção do renderizador muda isso.
10. Resolução dinâmica abaixo de 540p quebrada (fica desligada).
11. Devolução de memória do pool de nível (A276): desligada por padrão desde que derrubou o jogo ao carregar o OLY230.
    Sem ela o jogo roda sessões longas sem crash, mas a memória usada cresce entre as fases. Liga com
    `sdmc:/switch/gow3/devolver_on`.
12. Ajudantes de compilação (A258): desligados por padrão desde que congelaram o jogo ~27 s num teste de estresse.
    Ligam com `sdmc:/switch/gow3/dk_burst` (1 ou 2).

## Baixo / depois

13. Divisão do lock do HLE (item 4 do plano de CPU).
14. PGO de novo.
15. Cache DKSH comprimido com dicionário (~6x menor no SD).
16. Nativos do módulo de ladrilhos: f_0x1fc7c0 feita (A324, +1,3 a +1,9% na luta de Olímpia); da f_0x1fcf30, o laço
    das luzes contra a grade (A335, +0,5% na caverna, igual na luta); falta a f_0x1fcab0 (pouco tempo). Culling por modelo:
    f_0x204e00 e f_0x2050d0 (com a f_0x205ac0) feitas (A326, +1,2% na caverna com a main no limite, +2,2% na luta);
    a contagem f_0x2e2690 e o laço 0x20f4a0 da f_0x20e910 feitos (A327, +0,4 a +0,9% na caverna); a f_0x1c4690 feita
    (A329, +1,0% na caverna). Ficam a f_0x20e130, a f_0x1e85d0, a f_0x1bafe0 e a f_0x1c52c0 (o tempo delas é espera de
    memória: pouco a ganhar). Os imports sem a trava ganharam um caminho rápido no despacho (A328, +0,5% na caverna,
    +5% na luta). Depois, f_0x1a6e70 / f_0x1a63e0 / f_0x2d6300 no worker.
    A main é plana (61 funções fazem metade dela): nativos um a um rendem ~0,5–2% cada.
17. Degamma por view sRGB em vez de no shader, tirando o bit da especialização (reduz variantes; exige um cache novo).
18. Do renut_nx_ultimate_base: geração de quadros LSFG no deko3d (custa GPU; seria uma opção desligada) e vídeos em
    H.265 (menos espaço no SD).
19. Arredondamento da lente de Hera (portado do GOW3rehooked): em todas as versões publicadas, e o save da issue #2
    (no Skorpius) já passou do jardim de Hera; provavelmente funciona, falta ver no console.

## Resolvido desde a lista de 23/12

- Código do NRO em páginas grandes (era o item 20): o hbloader mapeia o código num endereço alinhado só a 4 KB, então
  o kernel o mapeava em páginas de 4 KB. No início do programa, os blocos de 2 MB inteiros do .text são copiados para o
  heap alinhado e mapeados de novo no mesmo endereço; as páginas antigas do carregador ficam de reserva para a memória
  sob demanda do jogo. +0,9% na caverna parada com a CPU no limite (A367).
- Blocos pretos no fogo da Caixa de Pandora, alguns segundos depois de girar a manivela na Chama Sagrada
  ([issue #10](https://github.com/KaueSantosOFC/OlympusPort/issues/10)): os shaders do jogo usam as multiplicações
  "legacy" do GCN (0 × qualquer coisa = 0, mesmo com infinito), e o tradutor fazia as formas de multiplicação e soma
  como conta comum: 0 × infinito dava NaN, preto. Todo shader traduzido agora compila no modo FMZ da GPU do Switch,
  que segue a mesma regra, e os recíprocos limitados (V_RSQ_CLAMP_F32, V_RCP_CLAMP_F32) param no maior float (A366,
  v0.1.10-alpha).
- A IntroLoaderThread esperando o contador de flips em laço (era o item 21): nos logs de 17/12 a 24/12 ela termina
  ao sair do carregamento inicial, antes de o jogo começar, e não roda nas lutas. Só ocupa núcleo nesse carregamento.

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
- Arquivo do jogo faltando deixava o símbolo de carregamento girando para sempre
  ([issue #3](https://github.com/KaueSantosOFC/OlympusPort/issues/3), perseguição ao Hermes: faltava
  `R_W_SOUL2.WAD` na cópia baixada pronta do jogador): agora um aviso na tela diz qual WAD não está no cartão e manda
  gerar o jogo de novo pelo gerador (A321).
- Ferramenta de tempo de GPU por shader (`gpuperfil`) e relatório do erro da GPU com tipo, endereço e trilha dos draws
  (A313, A317).
- Crash ao entrar no prédio das Cavernas ([issue #5](https://github.com/KaueSantosOFC/OlympusPort/issues/5)): o
  `CAV200.WAD` do cartão do jogador não lia até o fim (errno 5) e o jogo montava a fase com parte do arquivo. Uma
  leitura de WAD que falha agora é tentada de novo e, se continuar falhando, o jogo para no carregamento com um aviso
  que diz qual arquivo copiar de novo (A333).
- Opção de vibração no menu do port (+ e − juntos, aba Jogo), que o jogo não tem nos menus dele
  ([issue #6](https://github.com/KaueSantosOFC/OlympusPort/issues/6)) (A332).
- Chão branco no pátio superior, na cena da besta ([issue #7](https://github.com/KaueSantosOFC/OlympusPort/issues/7)):
  a limpeza de cor e profundidade feita por um draw (DEPTH_CLEAR_ENABLE) gravava o z do próprio draw por cima da
  limpeza, os reflexos do chão molhado falhavam todos e o shader do chão caía no mapa de cubo, branco. O draw de limpeza
  não grava mais o próprio z (A353).
- Tela branca na cutscene depois de quebrar a corrente nos Três Juízes
  ([issue #9](https://github.com/KaueSantosOFC/OlympusPort/issues/9)): o vídeo herdava a mistura aditiva dos últimos
  draws do quadro anterior e cada quadro somava ao anterior, porque a função que o jogo chama para pôr a GPU no estado
  padrão (sceGnmDrawInitDefaultHardwareState200) não escrevia nada. Ela agora escreve a mesma sequência da biblioteca
  do PS4 (A356).
- Imports que o jogo chamava sem implementação (strdup, getargc, getargv, munmap) e os atributos de vídeo
  (sceVideoOutSetBufferAttribute, sceVideoOutGetResolutionStatus) feitos; a família sceLibcMspace* usa o heap do jogo
  (A357).
- Derivada vertical zerada nos pixel shaders que leem o vizinho do quad: o UAM multiplicava todo dFdy (e o fwidth,
  e o y do interpolateAtOffset) por um estado que o deko3d não preenche e que ele gravava como 0, então a linha de
  baixo do quad lia a própria linha (derivadas manuais verticais 0, máscara do WQM sem os vizinhos de cima e de
  baixo). A multiplicação saiu; só os módulos com derivada vertical são refeitos, o resto do cache continua valendo
  (A358).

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
