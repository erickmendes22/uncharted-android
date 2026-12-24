# Spider-Man Daedalus para Android

## Otimização de desempenho

- Continue o trabalho até entregar o APK assinado com ganho significativo. Um resultado pequeno, nulo ou negativo exige investigar a causa, implementar outra melhoria e repetir os testes conjuntos. Não encerre o trabalho por causa de um resultado insuficiente e não entregue uma build de desempenho só para cumprir a etapa de empacotamento.
- A meta atual é superar 10 ms de redução por quadro em uma projeção realista do conjunto, rumo a 16,67 ms em gameplay. Compare cargas equivalentes, incluindo trechos pesados, e verifique as travadas. Não some tempos sobrepostos, escolha apenas o melhor caso nem apresente um teste sintético como FPS medido no telefone.
- Teste as otimizações compatíveis juntas contra a referência, conferindo correção e regressões. Use medições individuais para diagnosticar o custo de cada etapa. Se houver um obstáculo, tente as alternativas disponíveis e continue o trabalho independente sem exigir testes do usuário.
- Mantenha 720p e ReadbackLinear em 1. No perfil AOT, fixe apenas Render e DrawRec em núcleos rápidos distintos. Preserve a afinidade das demais threads e evite reversões por mudança de carga. Não reduza qualidade gráfica para atingir a meta.
- Toda build do Spider-Man deve preservar e empacotar as mudanças dos dois caminhos de execução: FEX (`libmain.so` e FEX/runtime atualizado) e AOT (`libmain_aot.so`, `libbbcpu.so` e o compilador AOT assinado/pinado). Não validar nem publicar uma build que contenha só as mudanças do AOT.
- Recompile apenas os componentes afetados quando possível. Verifique o pacote, a versão, a assinatura de atualização, o alinhamento e os símbolos nativos antes da entrega. Publique apenas código e documentação do projeto na branch autorizada, sem arquivos do jogo, chaves ou logs pessoais.
