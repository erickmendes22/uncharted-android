# Elden Ring Daedalus

Estas instruções se aplicam ao trabalho de desempenho e compatibilidade do Elden Ring no Android.

## Regra de entrega

- Nunca faça uma entrega parcial. Salvo se o usuário pedir a interrupção, continue até entregar o APK verificado com um link de download funcional. Quando a Turnip fizer parte do pedido, entregue os dois arquivos juntos. O usuário informou que poderá excluir o chat em caso de descumprimento.
- Trate patches, relatórios e resultados intermediários como registros de trabalho. Uma rodada abaixo da meta exige investigar a causa, testar outros candidatos, combinar os que não apresentarem regressão e repetir o ensaio conjunto. Continue na mesma sessão, sem agendar retomadas periódicas.
- Respeite as condições de publicação do usuário. Para a 0.2.13 e a ER6, publique o código e os testes somente após atingir no ensaio conjunto as reduções de 1 ms de CPU, 0,7 ms de espera do jogo e 2 ms de GPU por quadro. Mantenha logs e medições privados. Não conte a mesma redução em duas métricas.
- Se a compilação falhar, examine os registros, corrija a causa e acompanhe a nova execução até verificar os arquivos disponíveis para download.

## Validação

- Antes da build, execute as validações de código, testes de regressão e ensaios sintéticos com cargas dos trechos pesados dos logs. Quando faltarem dados, registre as hipóteses e os limites das estimativas. Diferencie estimativas, resultados sintéticos e medições reais. Melhore a telemetria para coletar os denominadores e custos faltantes na próxima execução, com agregados por janela de cinco segundos e detalhes limitados; não imprima uma linha por draw.
- A validação no hardware Adreno nunca pode impedir a geração do APK: sem o APK não há como testar as alterações no aparelho. Gere o APK de teste pelo GitHub Actions mesmo quando a confirmação em hardware estiver pendente. Identifique explicitamente o que ainda precisa de validação e mantenha controles A/B para caminhos experimentais.
- Inclua a investigação e correção do crash de inicialização no Qualcomm 891.14. Preserve o resultado dos shaders e use o caminho de renderização compartilhado com Turnip quando o driver oferecer os recursos necessários. Use os logs exportados pelo app.
- Acompanhe a execução do GitHub Actions até concluir e verifique o APK antes de entregá-lo. Valide a inicialização, estabilidade e ganhos reais com os novos logs do dispositivo depois da geração; não afirme que a meta foi atingida sem evidência.
