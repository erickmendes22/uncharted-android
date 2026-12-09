# Elden Ring Daedalus para Android

O alvo experimental `com.daedalus.eldenring` reutiliza a preparação local, o
launcher, o runtime Bionic/FEX e o Vulkan da branch
[`spiderman-daedalus-android`](https://github.com/erickmendes22/uncharted-android/tree/spiderman-daedalus-android).
O primeiro teste usa os gráficos originais e o limite do apresentador em 30 FPS.

## Arquivos da sua cópia de PS4

| Caminho | Uso |
| --- | --- |
| `eboot.bin` | Executável x86-64. A preparação atual lê um PS4 SELF já extraído com segmentos em claro. |
| `sce_sys/param.sfo` | Identifica o jogo e a atualização com `TITLE_ID` e `APP_VER`. |
| `sce_module/libc.prx` e `sce_module/libSceFios2.prx` | Módulos vinculados pelo preparador para a libc e as rotinas de E/S do jogo. |
| `sce_module/libSceNpCppWebApi.prx` | Módulo vinculado no perfil Elden Ring. O executável 01.00 referencia 328 de suas funções. |
| Restante da pasta do jogo | Mantenha a árvore original, incluindo bancos de áudio, arquivos de dados e demais módulos presentes. O runtime monta a pasta inteira em `/app0`. |

O launcher reconhece `CUSA18723`, `CUSA28527` e `CUSA28863`, os três IDs
usados no [perfil do Bachata R27](https://github.com/erickmendes22/Bachata-S4-Plus/blob/fix/elden024-remove023-r27/tools/core025-compat/README-R27.md),
e a [edição japonesa `CUSA18581`](https://serialstation.com/contents/groups/dce6df1b-9091-4c31-ae14-a3e875854384).
Use os arquivos de uma única cópia correspondente à mesma região e atualização.
Para o primeiro teste, a referência é a versão PS4 **01.00**. O executável
verificado tem SHA-256
`1c47e284f20b449ecccf46f00f2dbf8501f922d802a72aa2768a92fa036a94ae`.

O inventário pode ser gerado na pasta extraída, sem copiar os arquivos do jogo.
Ele lista caminhos, tamanhos, metadados e hashes dos executáveis e módulos.
Execute na raiz deste repositório:

```sh
python3 scripts/spiderman_manifesto.py "/caminho/Elden Ring PS4" \
  --jogo elden-ring --imports -o elden-ring-manifesto.json
```

O primeiro diagnóstico pode usar os cinco arquivos das quatro primeiras linhas
da tabela. Para testar menu e gameplay, selecione a pasta completa no Android.
O APK e o repositório contêm apenas o código e os componentes do port.

## Build experimental

Com o SDK e o NDK indicados nas [instruções Android](README.md):

```sh
ELDEN_RING=1 WORK="$PWD/.android-work" bash android/scripts/build_all.sh
```

O APK é gerado em `.android-work/apk/elden-ring-android.apk`. No launcher,
selecione a pasta que contém diretamente o `eboot.bin`. A preparação ocorre no
aparelho. O log da execução pode ser exportado em **Settings → Diagnostics**.

## Estado do runtime

O executável 01.00 contém 1.087 símbolos externos identificados por biblioteca e
NID, dos quais 1.085 são usados nas relocações do executável. A preparação de
`CUSA18723` 01.00 com os três módulos gerou a imagem de boot, com 573 vínculos
entre módulos. O binário referencia os bancos de áudio `sd.bhd` e `sd.bdt`; seus caminhos
no disco e os demais arquivos de dados devem ser confirmados pelo inventário da
pasta PS4. O conjunto de imports inclui `libSceGnmDriver`, `libSceVideoOut`,
`libSceAudio3d` e serviços de sistema. A contagem inclui imports que podem
ficar fora do fluxo offline. O primeiro log de execução determina quais funções
o jogo chama durante o boot e onde o port precisa de adaptação.

No teste de CPU em Linux x86-64 com o dump `CUSA18723` 01.00, os três
inicializadores retornaram sucesso e o executável chegou a `sceVideoOutOpen`.
Esse teste usa o runtime sem Vulkan. O primeiro frame, o menu e o gameplay
dependem de validação no Android com a pasta completa.
