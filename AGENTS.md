# Elden Ring Daedalus

Estas instruções se aplicam ao trabalho de desempenho e compatibilidade do Elden Ring no Android.

- Continue o trabalho até Erick pedir para interromper ou até a geração bem-sucedida do APK no GitHub Actions. Um teste abaixo da meta exige investigar e testar a próxima mudança com potencial de ganho.
- Antes de disparar a build, teste as mudanças com a carga dos trechos pesados dos logs. Comprove pelo menos 1 ms de redução de CPU por quadro e cerca de 3 ms de redução de GPU com Turnip. Identifique o que foi medido no aparelho e o que foi medido em bancada. Um ensaio sintético de um trecho sozinho não comprova a meta do quadro inteiro.
- Inclua a correção do crash de inicialização no Qualcomm 891.14. Preserve o resultado dos shaders e use o caminho de renderização compartilhado com Turnip quando o driver oferecer os recursos necessários. Use os logs exportados pelo app.
- Após comprovar as metas, gere o APK no GitHub Actions, acompanhe a execução até terminar e verifique o APK antes de entregá-lo.
