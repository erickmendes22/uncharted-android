# Elden Ring Daedalus 0.1.59

Em **Patches → Optional patches**, a opção **VRS 2×2 on cutout materials** inclui apenas os shaders `9c0e8998`, `b572822e` e `455f6cb8` que concentram o custo dos recortes no G-buffer. Ativá-la também ativa o VRS opaco. A opção começa desligada. O shader continua executando seus descartes, e a decisão de cobertura passa a operar na taxa 2×2 nos fragmentos elegíveis. Isso pode alterar bordas finas. O caminho exige suporte do driver, amostragem padrão, uma amostra e os anexos opacos existentes. Shaders com escrita em memória, operações de subgroup, sample mask ou profundidade de saída preservam a taxa original. O cache desse modo é separado por versão e identidade do driver.

Em **Patches → Effects and shadows**, os novos controles **Disable screen-space ambient occlusion** e **Disable decals** gravam zero nos flags nativos de `Gconfig_SSAOQuality` e `Gconfig_DecalQuality` do executável PS4 01.00. Cada opção é independente da resolução e das demais. Esses controles atuam antes da emissão dos comandos de renderização correspondentes.

## Teste e estimativa

Com o SELF 01.00 original, confirmei os bytes e a geração das receitas para as oito opções isoladas e em conjunto, em resolução nativa e nas opções do launcher. O gerador rejeitou um byte de boot divergente. O teste de política VRS cobre os três shaders com a opção desligada e ligada, a rejeição do quarto shader e os bloqueadores de MSAA, sample mask, subgroup e cobertura de profundidade. A lógica de early tests continua preservando os descartes.

No log do Qualcomm 891.14 da 0.1.58, às 21h36, usei 21 janelas com pelo menos 1.000 draws por quadro, zero compilações, oito amostras válidas, zero marcas perdidas e intervalo ocioso de GPU de até 8 ms. Os segmentos dos três shaders somaram 6,95 ms na mediana. O grupo com mais de 900 draws no G-buffer apresentou 9,22 ms na mediana e 12,08 ms no pico.

Com a hipótese de 2,5–3 pixels úteis por fragmento 2×2 e 50–70% do tempo dos segmentos proporcional a invocações de fragmento, o modelo estima **2,77–4,30 ms** na mediana do grupo pesado e **2,08–3,24 ms** na mediana das 21 janelas. Esses intervalos dependem da ocupação, da frequência do chip e da fração de pixels realmente elegível. Esses valores são estimativas para o Qualcomm.

Aplicando o mesmo modelo ao log do Turnip V39 patched da 0.1.57, os três shaders somaram 4,58 ms na mediana de 17 janelas pesadas com cache quente e 5,85 ms no pico. A projeção de VRS nesse recorte é de **1,37–2,14 ms** na mediana e **1,76–2,73 ms** no pico. O ganho adicional dos controles de SSAO e decals ainda precisa ser separado no aparelho. A validação local cobre a elegibilidade dos shaders e as regressões de renderização. A medição do VRS requer o Adreno.

O estágio B chegou a 14,93 ms no fim da sessão com cache quente. Reproduzi em CPU a carga de 4.200 acessos a samplers por quadro, variando 12 a 120 chaves distintas. Um atalho que elimina a consulta e o mutex nos acertos economizou 0,004–0,035 ms no host e ficou fora da build. Os patches de SSAO e decals visam reduzir trabalho antes dos binds. A economia de pelo menos 1 ms de CPU ainda precisa ser confirmada.

Para o teste no aparelho, mantenha o mesmo driver, 1024×576, limite de FPS e condições de gameplay. Compare VRS opaco com e sem a opção de recortes depois de aquecer cada cache. Os hashes alvo aparecem nas contagens de VRS por janela. Depois, repita com SSAO e decals desativados para medir o ganho adicional em GPU ativa e CPU no estágio B.
