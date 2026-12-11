# Elden Ring Daedalus

Estas instruções se aplicam ao trabalho de desempenho e compatibilidade do Elden Ring no Android.

- Continue o trabalho até Erick pedir para interromper ou até a geração bem-sucedida do APK no GitHub Actions. Um teste abaixo da meta exige investigar e testar a próxima mudança com potencial de ganho.
- Antes da build, execute as validações de código, testes de regressão e ensaios de bancada disponíveis. Use os logs dos trechos pesados para orientar o trabalho. As metas são pelo menos 1 ms de redução de CPU por quadro e cerca de 3 ms de redução de GPU com Turnip. Diferencie estimativas, resultados sintéticos e medições reais.
- A validação no hardware Adreno nunca pode impedir a geração do APK: sem o APK não há como testar as alterações no aparelho. Gere o APK de teste pelo GitHub Actions mesmo quando a confirmação em hardware estiver pendente. Identifique explicitamente o que ainda precisa de validação e mantenha controles A/B para caminhos experimentais.
- Inclua a investigação e correção do crash de inicialização no Qualcomm 891.14. Preserve o resultado dos shaders e use o caminho de renderização compartilhado com Turnip quando o driver oferecer os recursos necessários. Use os logs exportados pelo app.
- Acompanhe a execução do GitHub Actions até concluir e verifique o APK antes de entregá-lo. Valide a inicialização, estabilidade e ganhos reais com os novos logs do dispositivo depois da geração; não afirme que a meta foi atingida sem evidência.
