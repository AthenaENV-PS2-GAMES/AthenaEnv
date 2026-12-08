# Melhorias do runtime do AthenaEnv

## APIs e contratos

| Frente | C | QuickJS |
| --- | --- | --- |
| Modo de vídeo e apresentação | `athena_screen_set_mode`, `athena_screen_set_flip_mode`, `athena_screen_wait_present` | `Screen.setMode`, `Screen.setFlipMode("vblank-async")`, `Screen.waitPresent` |
| VRAM e RAM do EE | `texture_manager_stats_read`, `get_memory_stats` | `System.getGraphicsMemoryStats`, `System.getMemoryStats` |
| Texturas indexadas | `athena_image_create_indexed_borrowed`, `athena_image_begin_update`, `athena_image_draw_triangles_ex` | `Image.allocDmaBuffer`, `Image.fromIndexed`, `image.beginUpdate` |
| Pool e pacote de páginas | `athena_image_pool_create`, `athena_page_archive_open`, `athena_page_archive_read`, `athena_image_pool_decode_page`, `athena_image_decode_page` | |
| Envio parcial à VRAM | `athena_image_set_partial_upload`, `graphics_surface_bind_rows`, `AthenaVramStats.partial_runs/partial_bands_reused` | |
| Efeitos sonoros | `athena_sfx_load_file_range`, `athena_sfx_load_memory`, `athena_sfx_cache_memory`, `athena_sfx_play`, `athena_sfx_get_memory_stats` | `Sound.Sfx.fromMemory`, `sfx.play`, `Sound.getMemoryStats` |
| Faixa preparada | `athena_sound_prepare_begin/step/take/destroy`, `athena_sound_stream_preload` | `Sound.Stream.preload` |
| Controle e cartão de memória | `<athena/gamepad.h>`, `<athena/memcard.h>` | `Gamepad`, `MemoryCard` |
| Medição | `athena_profiler_ticks`, `athena_profiler_elapsed`, `athena_profiler_sampler_start/stop/read` | `Profiler.ticks`, `Profiler.ticksToMilliseconds` |

Selecione os módulos com `node tools/modules.js configure --modules=archive,cdrom,draw,font,gamepad,image,memcard,profiler,screen,sound,system,usbmass,video`. Os manifestos resolvem as dependências transitivas. O SDK exporta a biblioteca e os headers selecionados sob `include/athena`. Um aplicativo C fornece `int athena_main(int argc, char **argv)`.

- `MEMORY_DIAGNOSTICS=1` ativa os contadores de despejo, falha, pico e atribuição. Uploads do último quadro, ocupação e residência são reportados nos dois builds. Um bloco reservado para upload aparece em `allocatedTextures`, e passa a aparecer em `residentTextures` quando o upload é concluído. O relatório separa superfícies com DMA pendente.
- `heapFree` inclui os chunks livres da newlib, somados independentemente de contiguidade. `heapTopSpan` soma o chunk do topo e o espaço ainda não solicitado via `sbrk`, sem descontar metadados, arredondamento ou alinhamento. O SDK instalado disponibiliza `mallinfo` sob o lock interno, que retorna valores agregados. `heapLargestFree` retorna `null` em JS e `heap_largest_free_known` vale zero em C. Use ocupação de slots e orçamento de bytes no cache de páginas.
- Uma imagem emprestada precisa de índices T4 ou T8 e CLUT CT32 em ordem CSM1. T4 usa o nibble baixo primeiro e largura par. Ambos os ponteiros precisam de alinhamento de 128 bytes. A área de pixels inclui padding até o quadword de DMA. Depois da criação, chame `begin_update` para escrever novamente em uma imagem desbloqueada. A destruição espera pelas referências de DMA antes de devolver o slot ou liberar o dono. Um erro de upload implica destruir a imagem antes de disponibilizar o loan para outro consumidor.
- `tools/pack_texture_pages.py arquivo.pak primeiro.png segundo.png` recebe PNGs indexados e preserva a ordem dos argumentos no índice. O cabeçalho `ATPK` contém a contagem e pares offset/tamanho em little endian. Cada registro `ATPG` contém dimensões, bpp, tamanhos de pixels, CLUT, bloco LZ4 e o payload. O leitor também aceita `CF2K`/`CF2P`. A leitura exige um descritor por consumidor. Após reset do IOP, descarte o descritor e reabra o pacote. A abertura verifica a ordem e os limites do índice. O decode valida o registro e grava diretamente no slot. `athena_image_decode_page` decodifica o mesmo registro em um bloco do heap que pertence à imagem e é liberado em `athena_image_destroy`. Use-o para páginas menores que o slot, como o port faz, para que elas não ocupem slots de 256 KiB.
- `athena_image_set_partial_upload(image, true)` liga o envio parcial. A textura é dividida em até 32 faixas de linhas (16 linhas numa página de 512). Cada desenho envia só as faixas que amostra, mais uma linha de margem para o filtro, e as faixas enviadas continuam residentes até a textura sair da VRAM ou ser invalidada. O padrão é desligado. As imagens do pool e de `athena_image_decode_page` já saem com o envio parcial ligado. Use só em texturas que o GS lê, nunca como destino de render, e com V dentro da imagem. `athena_image_copy_vram_block` envia antes as linhas que a cópia lê da origem e a imagem inteira do destino, então a cópia funciona com o envio parcial nos dois lados. V fora dela, como em textura repetida, faz o desenho enviar a textura inteira. Lock e upload explícito enviam a imagem inteira. Trocar o modo descarta a cópia na VRAM. Os desenhos de sprite, lista de sprites e listas de triângulos passam o intervalo de V. Os demais caminhos enviam a textura inteira.
- `athena_sfx_load_file_range` envia para a SPU2 um intervalo delimitado de um arquivo APCM e mantém o caminho, o offset e o tamanho para reenvio após reset. Passe `-1` para abrir pelo caminho ou empreste um descritor já aberto com acesso exclusivo durante a chamada. A API de memória copia APCM para um orçamento de EE configurável, de 2 MiB por padrão. A promoção à SPU2 roda na thread que chama `load_memory` ou `play` e pode liberar apenas o sufixo recuperável do alocador de amostras. Vozes em uso impedem a liberação. Um reset do IOP conserva a cópia no EE. A preparação WAV/OGG reserva até o orçamento global de 8 MiB por padrão. O objeto pronto fornece um stream que toca a partir dessa memória. Se um reset ocorre durante uma carga incremental, o próximo passo cancela a carga e devolve o orçamento. Destruir o objeto cancela uma leitura ainda incompleta.
- `athena_disc_io_set_enabled(true)` coordena o acesso óptico de música, páginas, efeitos, reprodução MPEG e `Video.probe()`. O vídeo usa descritores e segura o semáforo durante cada operação de abertura, leitura, posicionamento ou fechamento. Seu buffer de 64 KiB é preenchido com leituras de até 16 KiB, liberando o semáforo entre elas para o feeder de áudio. A destruição aguarda a saída da thread antes de fechar o arquivo. `athena_disc_io_stats` registra aquisições e ticks de espera. O contador de underruns mede ocasiões em que o feeder precisou inserir silêncio.
- Faça uploads, alterações em objetos JS e operações de apresentação na thread do jogo. Decodificação de arquivos em RAM pode rodar em worker quando o arquivo e os dados têm um único dono. O teste registra a negociação de padman e permite observar o intervalo antes das cargas. A prontidão do slot 0 depende de chamadas a `athena_gamepad_core_update`. Use timeout quando o jogador pode iniciar sem controle.
- O flip assíncrono usa double buffering com vsync. O quadro entra na fila depois do envio ao GS. A interrupção apresenta o buffer somente quando FINISH está sinalizado e a próxima emissão de desenho aguarda sua disponibilidade. Transições de modo e de vsync aguardam a apresentação anterior.
- `QUICKJS_FAST_ALLOC=1` seleciona o alocador de classes de tamanho do runtime principal. Alocações grandes passam pela newlib. O heap de cada runtime retém suas arenas até o encerramento. O limite JS contabiliza a capacidade dos blocos vivos, e o uso do heap do EE também inclui arenas retidas. Workers mantêm o alocador padrão.
- Em C, subtraia os ticks como `uint32_t` para lidar com a volta do Count. O sampler usa Timer1 e mantém amostras de PC e tick em um buffer fixo. A resolução de símbolos ocorre no host, com o ELF que produziu o log.
- `<athena/ee_fpu.h>` oferece um modelo host optativo de operações escalares com bits de entrada/saída. O EE usa expoente 255 para valores finitos, elimina subnormais e pode truncar ou saturar conforme a operação. `0x7f7fffff` é o `FLT_MAX` IEEE finito. No perfil PCSX2 testado, `1 / 0` gerou esse valor. O modelo host representa a saturação do EE como `0x7fffffff`. Os vetores do console permitem verificar diferenças de configuração e de arredondamento. [Notas sobre a FPU do EE](https://ps2build.dev/guide/optimization)

## Build e execução

Em um checkout dedicado, configure os módulos acima. Os comandos abaixo assumem a imagem local `athenaenv-build`, criada a partir do Dockerfile do projeto.

```sh
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/src" athenaenv-build \
  make -j8 MEMORY_DIAGNOSTICS=1 EE_BIN_PREF=athena_diagnostics
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/src" athenaenv-build \
  make -j8 MEMORY_DIAGNOSTICS=0 EE_BIN_PREF=athena_standard
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/src" athenaenv-build \
  make -j8 QUICKJS_FAST_ALLOC=1 EE_BIN_PREF=athena_fast
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/src" athenaenv-build \
  make -j8 sdk RUNTIME=native MEMORY_DIAGNOSTICS=1
```

Compile a suíte C como aplicativo externo, a partir dos headers e da biblioteca exportados.

```sh
RUN_DIR="$(mktemp -d /tmp/athena-validation.XXXXXX)"
mkdir -p "$RUN_DIR/example"
cp tests/pcsx2/runtime_improvements/{Makefile,native.c} "$RUN_DIR/example/"
docker run --rm -u "$(id -u):$(id -g)" \
  -v "$PWD/dist/athena-sdk:/sdk:ro" -v "$RUN_DIR/example:/example" \
  athenaenv-build make -C /example ATHENA_SDK=/sdk
```

O preparador requer Python com Pillow, liblz4 e FFmpeg. As imagens, as páginas e os tons da suíte são sintéticos. A opção `--iso` requer xorriso. Em todas as rodadas use um diretório novo.

```sh
python3 tools/prepare_runtime_validation.py --elf "$RUN_DIR/example/improvements.elf" \
  --out "$RUN_DIR/native" --runtime native --target pcsx2 --iop-reset
python3 tools/prepare_runtime_validation.py --elf bin/athena_diagnostics.elf \
  --out "$RUN_DIR/quickjs" --runtime quickjs --target pcsx2
```

### PCSX2 via Flatpak

Crie um perfil em `$RUN_DIR/profile/PCSX2`, com a BIOS em `bios`, o caminho `Bios = bios`, `HostFs = true`, `EnableFileLogging = true` e `EnableEEConsole = true` no `inis/PCSX2.ini`. Use X11 e xdotool para as capturas.

```sh
python3 tools/run_pcsx2_validation.py --share-root "$RUN_DIR" \
  --data-path "$RUN_DIR/profile" --elf "$RUN_DIR/native/athena.elf" \
  --log "$RUN_DIR/native-ee.log" --timeout 45 --x11 \
  --marker 'ATHENA_IMPROVEMENTS COMPLETE_PASS' \
  --failure-marker 'ATHENA_IMPROVEMENTS COMPLETE_FAIL' \
  --snapshot-point 'ATHENA_IMPROVEMENTS VIDEO 0' "$RUN_DIR/ct16.png" \
  --snapshot-point 'ATHENA_IMPROVEMENTS VIDEO 1' "$RUN_DIR/ct24.png" \
  --snapshot-point 'ATHENA_IMPROVEMENTS VIDEO 2' "$RUN_DIR/ct16s.png" \
  --snapshot-point 'ATHENA_IMPROVEMENTS VIDEO 3' "$RUN_DIR/ct32.png" \
  --snapshot-point 'ATHENA_IMPROVEMENTS TRIANGLES' "$RUN_DIR/triangles.png" \
  --snapshot-point 'ATHENA_IMPROVEMENTS COMPLETE_PASS' "$RUN_DIR/result.png"
python3 tools/report_runtime_validation.py --check "$RUN_DIR/native-ee.log"
```

Repita o runner para cada ELF QuickJS. Para testar o dispositivo virtual de CD, prepare duas ISOs da suíte C com `--media iso --iso CAMINHO`. Na segunda use `--disc-lock`. Passe `--iso` ao runner no lugar de `--elf`. Use a linha `DISC` para comparar tempo de espera, vazão e underruns. Com `--symbols`, o relatório recebe a saída de `mips64r5900el-ps2-elf-nm -n` e agrega os PCs por símbolo.

O teste de host cobre o preenchimento do buffer óptico, leituras curtas, EOF, rewind e erros de I/O.

```sh
cc -std=c11 -Wall -Wextra -Werror -Isrc/core/include tests/host/video_file_test.c \
  -o "$RUN_DIR/video_file_test"
"$RUN_DIR/video_file_test"
```

Para testar vídeo e música no mesmo disco, compile o aplicativo nativo e monte a ISO com os dois arquivos sintéticos.

```sh
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/src" athenaenv-build \
  make -j8 RUNTIME=native APP_SRCS=tests/pcsx2/video_disc_io.c EE_BIN_PREF=video_disc_io
mkdir -p "$RUN_DIR/video-disc"
cp bin/video_disc_io.elf "$RUN_DIR/video-disc/athena.elf"
printf 'audsrv = true\n' > "$RUN_DIR/video-disc/athena.ini"
printf 'BOOT2 = cdrom0:\\athena.elf;1\nVER = 1.00\nVMODE = NTSC\n' > "$RUN_DIR/video-disc/SYSTEM.CNF"
ffmpeg -f lavfi -i testsrc2=size=320x240:rate=25 -t 1.6 \
  -c:v mpeg2video -pix_fmt yuv420p -q:v 3 -g 10 -f mpeg2video "$RUN_DIR/video-disc/CLIP.M2V"
ffmpeg -f lavfi -i sine=frequency=440:sample_rate=22050 -t 2.7 \
  -ac 1 -c:a pcm_s16le "$RUN_DIR/video-disc/TONE.WAV"
xorriso -as mkisofs -iso-level 3 -allow-lowercase -full-iso9660-filenames \
  -o "$RUN_DIR/video-disc.iso" "$RUN_DIR/video-disc"
python3 tools/run_pcsx2_validation.py --share-root "$RUN_DIR" --data-path "$RUN_DIR/profile" \
  --iso "$RUN_DIR/video-disc.iso" --log "$RUN_DIR/video-disc.log" --timeout 45 \
  --marker 'VIDEO_DISC_IO PASS' --failure-marker 'VIDEO_DISC_IO FAIL'
```

O teste verifica o probe, o fim da reprodução, o reinício com loop e a continuidade do áudio após destruir o vídeo durante a reprodução. O ELF também roda diretamente de uma pasta com `CLIP.M2V` e `TONE.WAV`. Nesse modo, a tela final identifica os arquivos locais e o contador de aquisições ópticas deve ficar em zero. Para rodar pelo OPL, coloque a ISO em `DVD/` na raiz do HD e confira o modo `ISO` na tela. O PCSX2 valida o fluxo com uma ISO montada. A verificação do OPL e a temporização do DVD físico exigem rodadas próprias no PS2.

### PS2 real

Prepare um diretório `--target ps2 --media usb --model MODELO` e copie seu conteúdo para uma pasta do USB gravável. Inicie `athena.elf` pelo carregador do console. Registre o modelo, a mídia, o modo de vídeo e a percepção do áudio junto de `validation.json` e `improvements.log`. O ELF exibe o resultado de cada caso e indica se o log foi salvo. Fotografe a tela final se a mídia for somente leitura. Use `python3 tools/report_runtime_validation.py --check improvements.log` para extrair os resultados. A suíte nativa mostra uma rampa nos quatro formatos, duas grades de triângulos com funções distintas e um retângulo em movimento durante o flip assíncrono. Observe dithering, quadros incompletos, tearing e som audível.

Repita a suíte nativa com controle conectado, desconectado e conectado durante a negociação. O relatório registra a prontidão ou o timeout. Por padrão o job de SFX começa depois desse ponto. Use `--pad-parallel` para iniciar o job durante a negociação e `--pad-expected ready|absent` para conferir o caso escolhido. Execute o caso de reset em USB com `--iop-reset`; o ELF fecha e tenta reabrir o relatório após o reset. Se o teste rodar em mídia óptica, passe `--media optical --iso CAMINHO`. Use `--log-path mass:/improvements.log` quando o dispositivo estiver montado e gravável. A tela final fornece o resultado em mídia somente leitura.

## Port local do Chaos Faction 2

Aplique `tests/pcsx2/runtime_improvements/chaos-faction2.patch` em uma cópia do port com `patch -d DIRETORIO_DO_PORT -p1 < tests/pcsx2/runtime_improvements/chaos-faction2.patch`. O build C passa a usar as APIs oficiais de imagem, páginas, vídeo, áudio e ticks. Execute o `tools/build_runtime.py --native --athena DIRETORIO_DO_ATHENAENV` a partir da cópia. O preparador abaixo usa os WAV já gerados pelo port para produzir OGG e montar um pacote de teste. O jogo prepara intro e loop na carga, adota as faixas sem abrir o caminho mais uma vez e usa o cache do EE para os efeitos que não couberem na SPU2.

```sh
python3 tools/prepare_cf2_zone3_validation.py --port DIRETORIO_DO_PORT \
  --elf DIRETORIO_DO_PORT/cf2.elf --out "$RUN_DIR/zone3" \
  --commit "$(git rev-parse HEAD)" --media iso --iso "$RUN_DIR/zone3.iso" --music-ogg
python3 tools/run_pcsx2_validation.py --share-root "$RUN_DIR" --data-path "$RUN_DIR/profile" \
  --iso "$RUN_DIR/zone3.iso" --log "$RUN_DIR/zone3-ee.log" --timeout 180 --x11 \
  --marker CF2_DONE --failure-marker CF2_FATAL \
  --snapshot-point 'CF2_VIEW prof' "$RUN_DIR/zone3.png"
python3 tools/report_runtime_validation.py --check "$RUN_DIR/zone3-ee.log"
```

Para a linha de base, use o ELF anterior e omita `--music-ogg`. Use o mesmo roteiro, perfil e mídia nas duas rodadas. Para HostFS, selecione `--media hostfs` no preparador e passe `--elf "$RUN_DIR/zone3/cf2.elf"` ao runner. O pacote é exclusivo para validação e inclui `assets/cf2_tour.txt`. Selecione outro roteiro com `--tour`. O relatório separa o histograma por tick das janelas de `CF2_PERF` e registra a adoção de cada faixa. No console, copie `zone3.log` do USB ou fotografe a tela com a duração média, p95 e pico do tick ao final do roteiro. As metas de `PLANO_C.md` continuam sendo a referência para promover uma ISO a release.
