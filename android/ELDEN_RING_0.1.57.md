# Elden Ring Daedalus 0.1.57

Os seis controles de **Effects and shadows** no launcher são independentes. Eles podem ser combinados com a resolução nativa, com 60 FPS e com as demais resoluções da lista. Cada controle começa desativado e é aplicado na próxima inicialização do jogo. O launcher valida o SHA-256 do `eboot` PS4 01.00 e os bytes originais de cada instrução na imagem de boot antes de criar a receita.

| Patch | Alteração no jogo |
|---|---|
| Disable depth of field | Zera os flags que habilitam a profundidade de campo nas cinco linhas do preset PS4. |
| Disable ToneMap bloom | Segue o salto usado pelo jogo para pular o desfoque e a composição do bloom no ToneMap. |
| Directional shadows: one cascade | Configura uma cascata direcional, em vez das quatro originais. O cálculo das divisões e os loops de renderização leem essa contagem. |
| Disable dynamic mesh shadows | Usa o caminho que omite a emissão das malhas marcadas para a etapa de geração de sombras. |
| Use coarsest available mesh LOD | Seleciona o último índice de LOD disponível nos três emissores de geometria identificados. |
| Limit grass instances to 8192 | Fixa o limite de instâncias de grama em 8.192. O valor padrão do jogo é 16.384. |

Os testes executaram o gerador da receita com o SELF 01.00 fornecido. Cada opção produziu as escritas esperadas. A combinação das seis passou em resolução nativa e nos demais presets. O gerador rejeitou uma imagem com um byte original alterado. A revisão conferiu o alvo do salto do bloom, a contagem de cascatas, o caminho de omissão das malhas de sombra e os índices válidos de LOD.

## Qualcomm 891.14

O log da 0.1.55 chega à transição do menu para o gameplay e rejeita o pipeline gráfico `99dba1b495426cee`. Nesse draw de profundidade, o estágio de tesselação gerado usava um varying do estado anterior do fragment shader. O vertex shader exportava `Location 0` e o tessellation control esperava `Location 1` para um pipeline sem fragment shader.

O caminho compartilhado gera os estágios auxiliares de posição para retângulos sem fragment shader, tanto na compilação em tempo real quanto ao restaurar o cache. A regressão usa uma saída `Position` independente, como o tradutor de vértices, e dados de fragmento deliberadamente incompatíveis. Com a camada Khronos ativa e llvmpipe, o teste confirmou a profundidade esperada em todos os 64 pixels e os três caminhos de recuperação gráfica. A passagem para gameplay no 891.14 depende de confirmação no aparelho.

## Turnip

A referência usa 12 janelas pesadas da 0.1.54 com 1.764–2.150 draws por quadro, zero compilações, pelo menos oito amostras válidas de GPU e zero marcas perdidas, em 1024×576. O atlas de sombras custou 2,28 ms na mediana e 2,94 ms no pico. O G-buffer custou 8,73 ms de GPU na mediana. Outros passes de cor somaram 5,53 ms. O bind total de profundidade consumiu 0,55 ms de tempo decorrido e o do G-buffer consumiu 2,70 ms.

| Parcela hipotética removida do atlas | Draws de sombra evitados na mediana | GPU estimada na mediana | GPU estimada na janela mais cara | Binds de profundidade estimados na mediana |
|---|---:|---:|---:|---:|
| 40% | 146 | 0,91 ms | 1,17 ms | 0,16 ms |
| 60% | 218 | 1,37 ms | 1,76 ms | 0,24 ms |
| 75% | 273 | 1,71 ms | 2,20 ms | 0,30 ms |

O modelo supõe redução proporcional de draws e de custo no atlas. Com quatro cascatas de mesmo custo, deixar uma cascata dá o cenário de 75%. A distribuição real pode variar. Os patches de cascata e de sombras dinâmicas atuam sobre trabalho sobreposto, então o ganho deve ser medido com eles combinados. DOF, bloom, LOD e grama podem cortar trabalho adicional, mas o log de referência agrega esses custos. A 273 draws removidos por quadro, a economia de CPU de 1 ms exige 3,67 microssegundos líquidos por draw contando a preparação no jogo e no emulador. Os tempos de binds na tabela medem só uma parte desse caminho.

Quatro fragment shaders de alto custo continuam fora do VRS. Os módulos no cache declaram interpolação por sample e contêm dois `OpDemoteToHelperInvocation` por módulo. A cobertura original do shader exige provar que esses ramos são inalcançáveis antes de ampliar a elegibilidade. O replay de preparação de tabelas de recursos teve redução de 0,05–0,18 ms de CPU no host e ficou fora do APK.

O teste no Turnip deve comparar a mesma rota com cache quente, a mesma resolução e o mesmo limite de FPS, em três grupos de opções. Usar a referência com todos os novos patches desligados, depois comparar as duas opções de sombras em conjunto e por fim ativar os seis patches. Comparar GPU ativa, atlas, G-buffer, outros passes de cor e tempo de CPU de cada estágio usando as janelas estáveis exportadas pelo aplicativo. As metas de 1 ms de CPU e cerca de 3 ms de GPU precisam dessa medição.

## Medição no aparelho com os seis patches

O log de 11 de dezembro de 2026 às 20h52 identifica a versão 0.1.57, o driver Turnip Gen8 V39 patched, a resolução 1024×576, o limite de 60 FPS e os seis efeitos ativos. O jogo entrou em gameplay e a sessão atual termina com o app indo para o segundo plano. O registro de encerramento na primeira linha se refere ao processo anterior. Esta captura valida o Turnip.

A comparação usa a 0.1.54 às 19h23, no mesmo driver, resolução e limite de FPS. Usei 12 pares únicos de janelas com zero compilações, pelo menos oito amostras válidas de GPU e zero marcas perdidas. As janelas de referência tinham pelo menos 1.700 draws por quadro. O pareamento minimiza diferenças de G-buffer e binds de compute, com tolerância de 8% e 12%, respectivamente. Draws de sombra e timings ficam fora do pareamento porque são resultados da mudança. As câmeras e as condições térmicas podem variar entre as capturas.

| Métrica por quadro | Mediana 0.1.54 | Mediana 0.1.57 | Mediana das diferenças por par |
|---|---:|---:|---:|
| Draws de sombra | 363,8 | 2,0 | −361,8 |
| GPU ativa | 18,44 ms | 16,27 ms | −2,24 ms |
| GPU no atlas de sombras | 2,28 ms | 0,10 ms | −2,19 ms |
| GPU no G-buffer | 8,73 ms | 8,36 ms | −0,30 ms |
| GPU em outros passes de cor | 5,53 ms | 5,45 ms | −0,11 ms |
| CPU em execução, estágio A | 11,04 ms | 8,63 ms | −1,77 ms |
| CPU em execução, estágio B | 11,35 ms | 9,71 ms | −1,22 ms |
| Maior custo de CPU entre A e B | 11,36 ms | 9,71 ms | −1,22 ms |
| Tempo de quadro mediano | 19,37 ms | 16,86 ms | −2,45 ms |
| FPS | 50,20 | 56,95 | +6,70 |

O corte mediano de GPU foi de 2,20–2,28 ms com tolerâncias de pareamento diferentes. No par com maior GPU de referência, o custo foi de 21,23 para 17,02 ms, uma queda de 4,21 ms. Já no pareamento pela mesma posição temporal da sessão, o ganho mediano no estágio de CPU mais caro foi de 0,42 ms. O pareamento por carga indica um ganho superior a 1 ms de CPU, com sensibilidade à fase da captura. O estágio B ainda atingiu 12,57 ms em uma janela de 1.609 draws. O resultado agregado confirma que o atlas responde pela maior parte da redução de GPU e não permite separar o ganho individual de cada efeito.

Os quatro fragment shaders de alto custo fora do VRS somaram 5,63 ms na mediana das janelas pareadas da 0.1.57. Esse valor soma os segmentos atribuídos aos shaders, incluindo trabalho além das suas invocações, e representa custo observado, não economia prevista. A passagem para gameplay no Qualcomm 891.14 segue pendente de um log desse driver.
