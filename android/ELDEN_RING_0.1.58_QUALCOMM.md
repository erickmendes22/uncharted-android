# Elden Ring Daedalus 0.1.58 no Qualcomm 891.14

O log da 0.1.57 das 21h00 confirma a transição para gameplay no Qualcomm 891.14. Os seis patches do executável estavam ativos em 1024×576, com limite de 60 FPS, como no log Turnip V39 patched das 20h52. A troca de driver levou o cache compartilhado a remover 2.335 arquivos e reconstruir os pipelines. O compilador aceitou 78 pipelines gráficos e 17 de compute após a recuperação SPIR-V canônica, com as otimizações do driver habilitadas.

## Comparação no mesmo aparelho

Todas as janelas de gameplay do Qualcomm registraram compilações. Usei as três janelas de carga pesada com quatro a seis compilações e 10 a 12 amostras válidas de GPU sem marcas perdidas. Pareei com janelas do Turnip sem compilações, por quantidade de draws e de binds. Com tolerâncias mais amplas e até 11 compilações no Qualcomm, os nove pares tiveram diferença mediana de 9,55 ms de GPU ativa e 7,56 ms de G-buffer. O tempo ativo de GPU usa timestamps dos comandos executados. As compilações podem influenciar a cadência e a frequência do dispositivo, de modo que ainda falta uma captura do Qualcomm com cache quente.

| Medida na carga pesada | Turnip | Qualcomm | Diferença mediana dos pares |
|---|---:|---:|---:|
| GPU ativa | 16,53 ms | 27,36 ms | +10,84 ms |
| G-buffer | 9,02 ms | 17,54 ms | +9,05 ms |
| Outros passes de cor | 5,23 ms | 6,28 ms | +1,05 ms |
| Depth total | 0,95 ms | 2,17 ms | +1,21 ms |
| Intervalos ociosos entre submissões | 1,46 ms | 0,35 ms | −1,11 ms |
| CPU em execução, estágio B | 9,41 ms | 10,57 ms | +0,99 ms |
| Tempo mediano de quadro | 17,00 ms | 27,41 ms | +10,41 ms |
| FPS | 57,4 | 35,8 | −22,6 |

A janela com menor custo total de compilação do Qualcomm teve quatro compilações que somaram 3,4 ms na janela inteira, cerca de 0,02 ms por quadro. Nesse par, o tempo mediano de quadro foi de 16,67 ms no Turnip para 27,47 ms no Qualcomm. A GPU ativa foi de 15,65 para 26,85 ms, e o G-buffer de 8,24 para 17,54 ms. Os dois executaram proporções semelhantes de VRS no G-buffer, 49,9% e 50,1%. Outra janela do conjunto de três teve uma compilação excepcionalmente cara, por isso esse par de 3,4 ms é a verificação direta com a menor interferência do cache frio.

## Alteração da 0.1.58

Os três PS `9c0e8998`, `b572822e` e `455f6cb8` usam `Sample` e descartam pixels. Seus segmentos somam 11,39 ms de GPU no Qualcomm nos três pares mais pesados. A nova variante conserva as operações e a cobertura e usa a interpolação central quando o pipeline do G-buffer tem uma única amostra na posição padrão e rasteriza a 1×1. O emulador verifica o SPIR-V real, inclusive no cache. Built-ins de amostra, operações dependentes de subgroup e interpolação explícita por amostra preservam o módulo original. O PS `8fb80459`, cujo log indica dependência de subgroup, continua no caminho original.

O teste com Vulkan e llvmpipe preservou os dois demotes e o mapa de cobertura e profundidade dos 64 pixels. A camada Khronos passou sem erros. No Qualcomm, o driver pode aceitar a variante ou manter o pipeline original. A variável `BB_ELDEN_CENTER_SAMPLE=0` no campo Advanced permite comparar os dois caminhos.

Economizar 3 ms nesses segmentos exige cortar 26% do custo agregado medido. O ganho desta alteração no 891.14 continua pendente de medição no aparelho. A CPU de gameplay continua sendo medida separadamente do tempo de compilação.

## Medição da 0.1.58 no aparelho

O log das 21h36 registra a 0.1.58, o Qualcomm 891.14, a resolução 1024×576, o limite de 60 FPS e os mesmos seis patches. A sessão chegou ao gameplay e termina ao enviar o app para segundo plano. A partir de 1.000 draws por quadro, com zero compilações, oito ou mais amostras válidas, zero marcas perdidas e intervalo ocioso de GPU de até 8 ms, há 21 janelas da 0.1.58. Nelas, a mediana de FPS foi 43,3, com intervalo de 36,9 a 54,1. A GPU ativa variou de 15,53 a 27,42 ms.

O pipeline relata `sampleShading=0` nos três PS alvo `9c0e8998`, `b572822e` e `455f6cb8`. O PS `8fb80459` continua com `sampleShading=1`. O log de módulos originais do cache confirma dois demotes em cada um. A normalização mantém a cobertura e os três PS alvo continuam em VRS 1×1.

Em seis pares de janelas de gameplay com grupos de draws e binds de carga semelhante, a 0.1.57 teve até 11 compilações por janela e a 0.1.58 teve zero. Usei o mesmo filtro de amostras e descartei intervalos ociosos de GPU acima de 8 ms. As diferenças medianas pareadas foram −0,90 ms de GPU ativa, −1,56 ms no G-buffer e −1,15 ms de CPU no estágio B. Como a referência teve compilações, a diferença de CPU mistura o efeito do cache e da fase da captura. Em dois pares com a referência limitada a 125 ms de compilação total na janela, o G-buffer caiu 2,76 ms em um par e subiu 0,97 ms no outro.

No par pesado em que o G-buffer melhorou, a versão anterior teve 1.485 draws a 35,8 FPS e a nova teve 1.409 draws a 39,6 FPS. Os três PS alvo somaram 11,80 → 8,91 ms, o G-buffer caiu 18,07 → 15,31 ms, GPU ativa caiu 27,36 → 25,76 ms e a CPU do estágio B ficou em 10,57 → 10,53 ms. O efeito de 3 ms na GPU ativa segue sem confirmação.

| Métrica em nove pares com cache quente | Turnip 0.1.57 | Qualcomm 0.1.58 | Diferença mediana por par |
|---|---:|---:|---:|
| GPU ativa | 14,61 ms | 20,05 ms | +6,52 ms |
| G-buffer | 7,00 ms | 11,00 ms | +4,96 ms |
| CPU em execução no estágio B | 8,00 ms | 10,48 ms | +2,06 ms |
| FPS | 59,6 | 48,9 | −10,7 |

A parte final do log da 0.1.58 expõe um gargalo adicional de CPU. Entre duas janelas com 1.409 e 1.464 draws, o estágio B foi de 10,53 para 14,93 ms. O bind total foi de 2,59 para 5,62 ms decorridos, com texturas de 1,47 para 3,39 ms e buffers de 0,67 para 1,40 ms. Os tempos de bind são aninhados e podem incluir espera. O número de imagens resolvidas pelo cache de conjuntos de texturas ficou entre 3.500 e 4.000 nessas duas janelas. Retirar 1 ms por quadro só desse caminho exigiria cerca de 0,25–0,29 microssegundos líquidos de CPU por imagem reaproveitada. O resultado confirma o alvo de investigação e ainda exige um teste do custo por operação.
