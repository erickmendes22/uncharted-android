# Elden Ring Daedalus · Turnip e validação da 0.1.55

A execução [Android APK 48889935787](https://github.com/erickmendes22/uncharted-android/actions/runs/48889935787) compila a 0.1.55 a partir de `255e164`. A correção resolve a compilação do teste de preload e permite que a conversão para SPIR-V 1.3 preserve o shader quando o único impedimento é uma decoração `NonWritable` numa variável local. Os testes com Vulkan e llvmpipe passaram nos três modos gráficos com leitura exata de depth, varying e UBO. Os testes compute passaram nos três modos com 4.096 valores de imagem R16 e 4.096 valores de buffer por modo. O log Qualcomm 891.14 das 18h12 é da 0.1.54. Nele as 14 tentativas de recuperação de compute passaram e a primeira falha fatal seguinte foi na criação de pipeline gráfico na transição para gameplay. A 0.1.55 precisa confirmar essa transição no aparelho.

## Medição com Turnip V39 patched

Capturas de 11 de dezembro de 2026 às 13h05 (0.1.46), 17h33 (0.1.52) e 19h23 (0.1.54), com o patch 1024×576 de 60 FPS. O pareamento usa apenas contagens de draws e binds, com pelo menos 1.700 draws por quadro e zero compiles em ambas as janelas. A comparação com a 0.1.46 admite épocas de captura diferentes porque a sequência de transições mudou. A comparação com a 0.1.52 admite variação de até 8% em draws e 15% nos grupos de binds dentro da mesma época inferida. GPU usa janelas próximas com pelo menos oito amostras válidas e zero perdas de marcas, somando os grupos ativos e excluindo os intervalos ociosos. As capturas podem variar em câmera e temperatura, e as janelas de CPU e GPU são próximas no log.

| Diferença mediana pareada, 0.1.54 menos a referência | Contra 0.1.46 | Contra 0.1.52 |
|---|---:|---:|
| Pares de CPU / GPU | 11 / 9 | 11 / 11 |
| Tempo de quadro mediano | −0,59 ms | −0,62 ms |
| Texturas, tempo decorrido | −0,99 ms | −1,12 ms |
| Buffers, tempo decorrido | −0,23 ms | −0,40 ms |
| Stage A, em CPU | −0,17 ms | +0,37 ms |
| Stage B, em CPU | +0,09 ms | −0,41 ms |
| Maior custo entre stage A e stage B | +0,08 ms | −0,46 ms |
| Processo inteiro, soma em CPU nos núcleos | −6,62 ms | −5,71 ms |
| GPU ativa | −0,74 ms | −0,42 ms |

As economias de tempo decorrido dos binds são aninhadas. O maior tempo de CPU por estágio é uma aproximação do gargalo, e os tempos dos núcleos do processo se sobrepõem. Os dados de carga pesada ainda ficam abaixo das metas de 1 ms de CPU e cerca de 3 ms de GPU.

## CPU

A mediana foi de 1.929 chamadas diferidas de push de descritores, 30.656 escritas, 3.989 vínculos de imagem reutilizados e 718 binds de pipeline já eliminados por quadro. O custo amostrado dos binds de pipeline evitados dá uma estimativa bruta de 1,01 ms na mediana, incluindo a sobrecarga do relógio. A promoção regional de conjuntos de textura estima 0,08 ms na mesma carga. Os dois caminhos já existem na 0.1.54.

Em `vk_pipeline_common.cpp`, `Pipeline::BindResources` ainda grava todos os descritores na maior parte dos draws. No ensaio Vulkan com llvmpipe, executei 1.929 despachos por rodada com 16 descritores por atualização. O candidato fez só uma escrita em 718 atualizações e preservou a saída dos 1.929 despachos em todas as 56 rodadas alternadas. Na parte estável do ensaio, a mediana pareada de CPU caiu apenas 0,052 ms por quadro sintético. Os 718 acertos foram escolhidos como hipótese de carga a partir dos binds de pipeline eliminados. Sua frequência real depende da igualdade de descritores. Esse resultado retira a atualização parcial isolada da lista de candidatos à meta.

Priorizar a preparação anterior ao push Vulkan nos dois estágios. No stage A, `TryPreparedPipeline` pode materializar tabelas por `RefreshFlatBuf` antes de desistir e cair em `GetProgram`, que as materializa novamente. Testar reutilização da leitura já feita dentro do mesmo draw com correspondência do programa, base e user data, mantendo a comparação de dados exata e o caminho original para mutação de memória. A cobertura de preparação variou de 45% a 89% entre as janelas pesadas. A frequência real da duplicação ainda precisa ser medida.

No stage B, testar reaproveitamento que também evite reconstruir a maior parte dos payloads e chamadas de bind, com igualdade exata por pipeline, layout e command buffer e validação de validade dos recursos. Manter push constants, referências aos recursos e barreiras. O bind do G-buffer custa uma mediana de 2,70 ms decorridos por quadro. Uma redução de 1 ms requer retirar cerca de 37% desse custo, com confirmação independente do ganho em CPU por estágio. A 718 reaproveitamentos, 1 ms exige 1,39 μs líquidos por reaproveitamento. A 400, exige 2,5 μs.

## GPU e VRS

| Grupo de GPU na 0.1.54 | Mediana pesada | Janela mais pesada |
|---|---:|---:|
| GPU ativa | 18,44 ms | 21,23 ms |
| G-buffer | 8,73 ms | 10,10 ms |
| Outros passes de cor | 5,53 ms | 5,89 ms |
| Depth total | 3,24 ms | 3,99 ms |
| Atlas D16 4096×4096, parte de depth | 2,28 ms | 2,94 ms |
| Compute | 1,15 ms | 1,17 ms |
| Transferência | 0,08 ms | 0,08 ms |

VRS já cobre uma mediana de 50,6% dos draws do G-buffer. Os quatro PS relevantes `9c0e8998`, `b572822e`, `455f6cb8` e `8fb80459` ficaram sempre fora. Seus módulos do cache têm dois `OpDemoteToHelperInvocation`, quatro a cinco decorações `Sample` e nenhum built-in de sample informado. O `discard=0` da linha antiga de workload vem da metadata parcial e contradiz as instruções impressas para os módulos. O tradutor injeta demote no export fragmentário quando `EXP.vm` está ativo e a máscara EXEC é falsa. É preciso simplificar essa condição após SSA e confirmar que cada demote é inalcançável. Se o descarte for real em qualquer ramo, preservar a cobertura original daquele shader. Só depois revisar os aliases de interpolação com um sample, anexos opacos e a ausência dos demais bloqueadores já verificados por `AllowsEldenCoarseShading`.

Ensaio local com SPIR-V Tools. Duas variantes fragmentárias sintéticas começaram com um demote cada. SSA, simplificação de instruções e remoção de ramos mortos eliminaram o demote que dependia de uma máscara sempre verdadeira, preservaram o demote controlado por input e mantiveram ambos os módulos válidos. O teste de política de VRS verificou aliases de interpolação, anexos e os bloqueadores existentes. Os módulos do jogo ainda precisam passar por essa prova individualmente.

Os segmentos rotulados com os quatro PS somaram 5,36 ms na mediana pesada e 6,61 ms na janela de 21,23 ms. O modelo de ocupação de quad 2×2 com três pixels por quad e 60% desse tempo escalando com a contagem de invocações projeta 1,73–2,65 ms e mediana de 2,14 ms, caso os quatro entrem em VRS. Com 80% e quad completo, a mediana sobe a 3,21 ms. São sensibilidades de um modelo, pois o perfil cobre segmentos inteiros e a fração escalável é desconhecida.

Buscar o restante nos escopos de renderização interrompidos. A carga pesada mostrou cerca de 94 quebras por transferência e 119 por barreiras por quadro, com 0,08 ms de transferências. Priorizar anexos que continuam com mesmo layout e dependências comprovadamente independentes, para evitar recargas de tiles entre draws do G-buffer e do atlas. Um ganho adicional de 1 ms com metade das quebras eliminadas exige aproximadamente 9,4 μs por quebra. Esse é o ponto de equilíbrio para o teste. O tempo por quebra permanece por medir. Os três shaders de sombra observados também usam built-ins de sample e demotes. A elisão do fragment shader de sombra e o descarte de draws de depth direto tiveram zero cobertura na carga capturada.

O script `scripts/compare_elden_logs.py` reproduz o pareamento para as capturas privadas. Para este recorte, aplicar o filtro de carga pesada antes de `match`, exigir as janelas GPU qualificadas antes dos deltas e manter a medição de CPU por estágio. Os testes sintéticos rodados nesta investigação verificam equivalência e limites do modelo. Os novos tempos precisam ser medidos em cache quente, na mesma rota e posição de câmera.
