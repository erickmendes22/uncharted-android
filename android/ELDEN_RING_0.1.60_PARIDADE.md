# Elden Ring Daedalus 0.1.60 · Qualcomm e Turnip

Os logs das 20h52 e 21h36 registram 1024×576, limite de 60 FPS, os mesmos seis patches do executável e VRS opaco nos dois drivers. No pareamento quente já registrado, o Qualcomm ainda gastou 6,52 ms a mais de GPU ativa e 2,06 ms a mais no estágio B de CPU. Os logs são de versões diferentes do app. A comparação na 0.1.60 deve usar a mesma build, câmera e opções.

| Divergência observada | Tratamento na 0.1.60 |
|---|---|
| A interpolação central em fragmentos de uma amostra era exclusiva do Qualcomm. | A mesma condição passa a valer nos dois drivers. Ela usa o módulo SPIR-V original para excluir built-ins de amostra, dependências de subgroup e outras operações incompatíveis. Mantém os descartes. |
| O emulador solicitava wave64 mesmo em estágios gráficos sem dependência de subgroup. | Usa o tamanho nativo nos módulos cuja independência foi verificada pelo SPIR-V. Continua solicitando wave64 para módulos dependentes quando o dispositivo anuncia suporte no estágio. |
| No Qualcomm, 63 pipelines gráficos deixaram push descriptors antes de receber o SPIR-V canônico que compilou. | Tenta primeiro o SPIR-V canônico com o layout push e o cache Vulkan originais. Os conjuntos comuns continuam disponíveis para recuperação. Os limites de push descriptor agora usam a mesma condição inclusiva no gráfico e no compute. |
| Os 17 pipelines compute do Qualcomm registrados com recuperação canônica passaram pela tentativa rejeitada com conjuntos comuns. | Quando o layout push é elegível, a variante canônica é tentada primeiro com o layout original. O template de push pode atender tanto a gráficos quanto a compute. |
| Trocar de driver invalidava o perfil de um diretório de shaders compartilhado. | Cada driver e versão usa um diretório próprio no Elden Ring. A primeira inicialização do modo padrão cria esse cache. Depois de aquecidos, trocar de driver preserva os dois caches. |

No replay do log de 21h36, os 63 pipelines elegíveis passaram por 63 tentativas sem cache e 63 tentativas com conjuntos comuns antes de aceitarem o SPIR-V normalizado. Se a forma canônica com push for aceita no 891.14, essas 126 tentativas intermediárias ficam fora do caminho. Em compute, até 17 tentativas comuns podem ser evitadas, de acordo com a capacidade anunciada pelo dispositivo. Essa contagem mede chamadas de compilação potencialmente evitadas. O ganho sustentado por quadro exige medição no Adreno.

Os testes usam a mesma saída de profundidade para comparar o módulo canônico com conjuntos comuns e com push descriptors. O teste compute confere o valor escrito na SSBO pelo template de push. A troca de cache abre duas variantes distintas e verifica que ambos os perfis sobrevivem ao fechamento e à reabertura. A cobertura do retângulo e do shader com demote é verificada nos 64 pixels.

O Qualcomm 891.14 deixa de anunciar `VK_EXT_attachment_feedback_loop_layout` e `VK_EXT_extended_dynamic_state3` no log. O emulador mantém os caminhos de compatibilidade para esses recursos. As diferenças de perfil do compilador incluem recursos de formato e memória compartilhada. O código continua respeitando a capacidade anunciada e o workaround de LDS do driver proprietário. A paridade de resultados e os tempos de GPU e CPU da 0.1.60 ainda precisam ser medidos nos dois drivers.
