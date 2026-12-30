# Win32Bridge x64 e o NT do host

## Decisão adotada

Usar o NT do host para executar operações e manter o estado de recursos que o processo UWP consegue possuir. O Bridge preserva a identidade de cada aplicativo, traduz os limites entre recursos e oferece serviços ausentes. A unidade de decisão é uma família de objetos com seu ciclo de vida completo. Uma mesma DLL pode conter funções de famílias diferentes.

O alvo comportamental dos aplicativos continua sendo Windows 7 x64. O host determina quais serviços estão disponíveis no dispositivo. O primeiro teste de desenho com DLLs guest passou no Xbox. As etapas seguintes distinguem medições no console, ensaios no PC e auditoria estática.

## Estado da implementação x64

| Família | Provedor e limite |
| --- | --- |
| USER32 | HostGeometry consulta a USER32 já presente no processo e verifica IntersectRect com destino sobreposto. Permite CopyRect, EqualRect, InflateRect, IntersectRect, IsRectEmpty, OffsetRect, PtInRect, SetRect, SetRectEmpty, SubtractRect e UnionRect por nome. |
| GDI32 | CombineTransform requer composição com ordem e destino sobreposto corretos. Os HDC e objetos selecionados continuam no MiniGDI. |
| Pintura de controles | DrawEdge e DrawFrameControl tentam usar USER32 e GDI32 do host em conjunto. Uma prova inicial cria um DC de memória e uma DIB de 32 bits e verifica se as duas operações desenham. Em chamadas elegíveis, o Bridge transfere os pixels resultantes para a superfície do MiniGDI, respeitando o recorte do guest. Transformações avançadas, escalas diferentes de 1:1 e falhas no caminho nativo usam a pintura do Bridge. |
| Arquivos | GuestStorage tenta obter um handle do StorageFile autorizado via IStorageItemHandleAccess. Para leitura local sem compartilhamento de escrita, pode reabrir e conferir volume e ID do arquivo. Para escrita síncrona na camada gravável, exige acesso genérico de escrita e conserva os direitos de leitura do guest. O stream mantém o cursor lógico compartilhado por handles duplicados. |
| Seções | PAGE_READONLY e PAGE_WRITECOPY podem usar o arquivo aberto diretamente. PAGE_READWRITE exige um handle com leitura e escrita. A seção nativa não estende o arquivo nem admite execução, exclusão pendente ou a camada inferior. O fallback usa uma cópia do stream em seção anônima. Seções independentes sobre cópias não garantem visibilidade imediata das alterações entre si. |
| Sincronização | HostWaitSet usa eventos privados do host sob demanda para esperas simples, WAIT_ANY e WAIT_ALL com até 63 objetos. Aceita eventos manuais e automáticos, semáforos, arquivos, threads e processos elegíveis. A posição zero interrompe a espera ao encerrar a sessão. APC, entrada, mutexes, timers e objetos com integração própria permanecem no dispatcher. |
| XML | HostXmlLite usa as fábricas do host com streams do Bridge. |

Em [GuestStorage](Bridge/GuestStorage.cpp), a escrita direta exclui append exclusivo, OVERLAPPED, NO_BUFFERING, WRITE_THROUGH e DELETE_ON_CLOSE. O Bridge só repete pelo stream quando o host indica uma operação sem suporte e transferiu zero bytes. Uma escrita parcial conserva a contagem transferida. Seções nativas permanecem válidas após fechar o arquivo e usam o flush do host. [HostReadSection.h](Bridge/HostReadSection.h)

Na [espera em grupo](Bridge/GuestKernel.cpp), o host acorda as threads e o dispatcher verifica e consome os sinais sob a mesma trava. Para WAIT_ALL, um objeto já pronto só precisa acordar a espera se for fechado. Quando outro membro sinaliza, o dispatcher volta a verificar todos, inclusive os que sofreram reset. WAIT_ANY preserva o primeiro índice de handles duplicados. Se a preparação ou espera nativa falhar, o dispatcher continua com o prazo original. [HostWaitSignal.h](Bridge/HostWaitSignal.h)

A primeira consulta de geometria fixa a seleção por módulo durante a vida do processo. Se a biblioteca faltar ou a prova falhar, segue a resolução do Bridge. O DesktopMode mantém a propriedade das janelas, das filas de mensagens e da apresentação. A pintura delegada usa apenas coordenadas e pixels na fronteira com o host. [HostControls.h](Bridge/HostControls.h) · [Gdi32Shims.cpp](Bridge/GDI/Gdi32Shims.cpp)

O teste de janela nativa funcionou no PC. No Xbox testado, `RegisterClassExW` retornou o erro 120 (`ERROR_CALL_NOT_IMPLEMENTED`). Isso impede o ciclo de janela desse protótipo e deixa em aberto quais operações de GDI funcionam isoladamente. Para as janelas dos PEs no Xbox, o DesktopMode continua responsável pela apresentação. A próxima etapa usa bibliotecas cliente do LiberNT com serviços gráficos do Bridge.

### Seleção global por processo x64

O pacote x64 do DesktopMode inclui sete DLLs em `GuestRuntimeDefaults\Windows\System32`. O [RuntimeHost](RuntimeHost.cpp) copia apenas os arquivos ausentes para `drive_c\Windows\System32`. A seleção vale para PEs AMD64 abertos pelo Files, pelo Start ou como processos filhos. A rota PE32 permanece separada.

| Imagem em System32 | Escopo |
| --- | --- |
| `ucrtbase.dll`, `msvcrt.dll` | Imagens completas do LiberNT. Os contratos `api-ms-win-crt-*` usam a UCRT. |
| `comctl32.dll` | Controles v5. A classe e seus callbacks pertencem ao módulo selecionado. |
| `libernt-user32.dll`, `libernt-gdi32.dll`, `bridgewin32u.dll` | Subconjunto gráfico por nome e serviços do Bridge. Sem a DLL de serviços, as rotas gráficas automáticas ficam no Bridge. |
| `libernt-mmio.dll` | Família MMIO. O restante de WINMM segue sua política normal. |

Cada processo lê o próprio perfil adjacente `<nome>.exe.dll-overrides` antes de registrar os padrões. A primeira linha válida para uma DLL tem prioridade. Por exemplo, o perfil abaixo exige a UCRT ao lado do EXE, desativa os controles do LiberNT e mantém os demais padrões.

```text
ucrtbase.dll
-comctl32.dll
```

O [carregador](Bridge/GuestModule.cpp) escolhe sob demanda e verifica tamanho e SHA-256 da cópia global contra o [catálogo compilado](Bridge/LiberNTSystem.inc). A verificação de exports por nome ou ordinal cobre os imports estáticos obrigatórios do EXE principal. Se a verificação falhar, a DLL inteira segue pelo Bridge. Uma DLL privada exigida pelo perfil continua obrigatória. Depois da seleção, falhas de inicialização ou exports ausentes em plugins e delay loads continuam visíveis. O carregador preserva a identidade em consultas pelo nome, por API set ou pelo caminho de System32.

O log distingue `DLL SYSTEM SELECTED` (seleção), `DLL SYSTEM FALLBACK` (motivo da recusa) e `DLL OVERRIDE ACTIVE` (caminho efetivamente carregado). Ao substituir os binários locais, regenerar o catálogo com `python Tools\Stage-LiberNTSystem.py`. O comando `Test-LiberNTCrt.py --controls --stage` já executa essa etapa. Se uma versão anterior estiver em System32, ela é preservada e a seleção automática exige a versão catalogada.

O [teste de política global](Tools/Test-LiberNTSystem.py) usa drives temporários com e sem perfil. Executar `python Tools\Test-LiberNTSystem.py` no prompt x64 do VS. Para validar no Xbox, abrir um PE comum sem perfil e conferir os caminhos registrados em `Win32Bridge-runtime.log`. Os bundles privados abaixo continuam úteis para testar a precedência.

### CRT completo do LiberNT em imagens guest x64

Os perfis por executável podem escolher `ucrtbase.dll` e `msvcrt.dll` adjacentes ao PE. Os contratos api-ms-win-crt usam a UCRT selecionada inclusive em LoadLibrary e GetModuleHandle. Sem perfil, o carregador aplica a política global de System32. Uma imagem exigida pelo perfil e ausente produz erro de carregamento. Isso evita combinar alocadores, FILE e estado de locale de provedores diferentes.

| Alvo completo do CMake | Exports | Stubs gerados pelo LiberNT | Imports ligados no Bridge | Delay-load |
| --- | ---: | ---: | ---: | ---: |
| ucrtbase | 2491 | 135 | 161 | 0 |
| msvcrt | 1222 | 24 | 158 | 3 |

Os números são da compilação local Release amd64. A contagem de stubs considera as funções geradas por spec2def e não mede a completude das demais. As DLLs vêm do checkout local LiberNT, derivado de ReactOS e Wine. Preservar créditos e observar as licenças dos fontes antes de redistribuir. VCRUNTIME e MSVCP continuam dependentes das rotas do Bridge. Os testes C++ usam FH3.

O [teste integrado](Tools/Test-LiberNTCrt.py) executa GuestRuntime no PC com drive temporário, sem XAML e sem os stubs de diagnóstico gerados pelo Bridge. Usa VS 2022 x64, CMake, Ninja e WinFlexBison no PATH. Para incluir o teste de controles, preparar LiberNTCombined como descrito abaixo. A opção --stage copia os bundles locais após aprovação.

```bat
cd Win32Bridge
python Tools\Test-LiberNTCrt.py --controls --stage
```

No PC passaram as duas provas de identidade, classificação Unicode, heap e arquivo, os oito casos de CrtValidation com ambas as DLLs e o ciclo da COMCTL32 com UCRT. A ListView usou a fonte do desktop virtual via SPI_GETICONTITLELOGFONT e apresentou 208 pixels na área do texto contra zero sem texto. FreeLibraryAndExitThread agora passa pela saída da thread guest, permitindo a conclusão de _beginthreadex. A entrada de console deriva eventos do texto recebido e não reproduz soltura de teclas físicas. HeapWalk está limitado aos heaps privados do guest.

No Xbox, abrir pelo Bridge em `C:\Windows\test_apps` os executáveis `LiberNTCrt\LiberNTUcrt.exe`, `LiberNTCrt\LiberNTMsvcrt.exe`, `LiberNTCrt\CrtValidation.exe` e `LiberNTCombined\LiberNTControls.exe`. Eles encerram automaticamente. Verificar a última SESSION nos arquivos de mesmo nome em `logs` e os registros DLL OVERRIDE ACTIVE, DLL OVERRIDE IAT e GUEST STUB CALL no runtime. O provisionamento só copia arquivos ausentes. Em instalações anteriores, conferir o perfil e as DLLs de LiberNTCombined. O teste de console físico permanece pendente.

### USER32 e GDI32 do LiberNT em DLLs guest

O teste privado x64 coloca as três imagens gráficas ao lado do executável e usa o perfil `<executável>.dll-overrides`. Os demais PEs usam por padrão as cópias de System32. O [carregador](Bridge/GuestModule.cpp) consulta a [lista de funções](Bridge/LiberNTGraphics.inc) para imports por nome e para consultas a módulos virtuais via `GetProcAddress`. Os demais nomes e os ordinais conservam a resolução normal. O carregador exclui os três provedores do redirecionamento de seus próprios imports para evitar ciclos.

| Imagem | Primeira etapa |
| --- | --- |
| `libernt-user32.dll` | 29 entradas. Retângulos, bordas, desenho clássico de controles, texto Unicode, obtenção de DC e pintura. O gerador usa os fontes de `windows/rect.c`, `windows/draw.c`, `windows/font.c`, `user/rtl/text.c`, três rotinas de `misc/dllmain.c` e as delegações de `user32.spec`. |
| `libernt-gdi32.dll` | 19 entradas. `LineDDA`, `CombineTransform`, arcos e caminhos. Os DCs de metafile ficam fora deste experimento. |
| `bridgewin32u.dll` | 25 serviços privados com assinaturas explícitas. Converte os tipos de arco e ângulos e usa imports públicos resolvidos pelo Bridge. As janelas, regiões, DCs e objetos selecionados pertencem à sessão guest. |

Por exemplo, `DrawEdge` executa o algoritmo de `draw.c` e desenha usando os pincéis selecionáveis do Bridge. `Arc` entra no código de `arc.c`, chama `NtGdiArcInternal` da [biblioteca de serviços](Tools/LiberNTGraphics/services.c) e chega ao rasterizador do MiniGDI. O registro da classe, a criação da janela e a fila de mensagens continuam no Bridge. As contagens descrevem entradas roteadas. Algumas delegam diretamente e dependem da cobertura do serviço correspondente.

O [gerador](Tools/Build-LiberNTGraphics.py) prepara os fontes em pasta temporária e usa o SDK do Windows. Mantém a árvore original intacta. Exclui a inicialização de CSR, as escritas na tabela de callbacks do PEB, a tabela de handles GDI do processo e a ligação a `win32ksys`. As duas DLLs completas ainda dependem desse estado e dos callbacks de janelas. A próxima etapa é dar a esses dados uma representação por sessão e thread antes de trazer os procedimentos de classe e controles que os consultam.

#### Validação curta no Xbox

Na raiz do repositório, em um prompt x64 do Visual Studio 2022, executar o comando abaixo antes de abrir a solução ou recarregar o projeto do shell.

```bat
python Win32Bridge\Tools\Build-LiberNTGraphics.py --stage
```

O comando prepara as três DLLs, [LiberNTGraphics.exe](GuestApps/Validation/LiberNTGraphics.cpp) e o perfil em `Win32Bridge\GuestApps\Staged\LiberNTGraphics`. A presença do perfil inclui o conjunto no pacote x64. Sem `--stage`, a saída padrão fica em `%TEMP%\Bridge-LiberNTGraphics-x64`. O shell copia apenas arquivos ausentes ao inicializar o drive. Em uma atualização do teste, manter as cinco peças na mesma versão no console.

Após o deploy, iniciar `C:\Windows\test_apps\LiberNTGraphics\LiberNTGraphics.exe` pelo Bridge. O teste termina sozinho e registra o resultado em `C:\Windows\test_apps\logs\LiberNTGraphics.log`. Ele compara a IAT, `GetProcAddress` e os endereços exportados pelas DLLs privadas. Depois verifica pixels, isolamento entre DCs, SaveDC/RestoreDC, desenho de texto, geometria e caminhos, cria uma janela, solicita pintura e a destrói. Um erro no primeiro grupo indica que a rota privada não foi confirmada. Se o executável não chegar a abrir, consultar os registros `DLL OVERRIDE` e `DLL IMPORT MISSING` do runtime. Executar diretamente pelo Explorer do PC não ativa o perfil do Bridge.

No teste do Xbox, o binário anterior ligou 95 imports, teve zero pendências e saiu com código 0. Os três grupos passaram em `LiberNTGraphics.log`. A janela era branca e fechava imediatamente depois do WM_PAINT. O resultado confirma as rotas e os testes do protótipo. A execução de USER32 e GDI32 inteiras e a disponibilidade de janelas do host continuam em aberto.

A revisão com prévia verifica dois pixels durante a repintura completa e mantém a janela com o resultado do desenho por até 1,5 segundo. A faixa verde indica sucesso do teste em memória e a vermelha indica falha. A linha `PREVIEW` confirma a leitura dos pixels no DC da janela. O resultado de pintura e destruição sai depois do fechamento. A auditoria estática encontrou rotas para os 103 imports. O teste isolado no Windows verificou as cores e a presença do texto em uma DIB para ambos os resultados. A apresentação dessa revisão no Xbox ainda está pendente. Ao iniciar por uma cópia em `C:\PortableApps`, conferir a versão do executável nessa pasta, que é independente da cópia em `test_apps`.

#### Controles completos com os provedores gráficos

O [segundo teste](GuestApps/Validation/LiberNTControls.cpp) carrega uma `comctl32.dll` v5 construída a partir das 29 unidades C do LiberNT. O perfil adjacente seleciona essa DLL, os três provedores do primeiro teste e a DLL de MMIO. A janela pai usa uma classe própria. Antes de criar os controles, o teste usa GetClassInfoExW e GetModuleHandleExW para identificar o módulo dos procedimentos de ListView e Header.

O loader procura o endereço da função entre as imagens selecionadas pelo perfil quando uma classe, janela ou subclasse publica um procedimento. Mantém o provedor até o desligamento do processo guest, mesmo que o aplicativo remova a classe antes disso. O primeiro registro produz `DLL OVERRIDE CALLBACK`. Se a inicialização do módulo falhar, o Bridge descarta os registros e ponteiros de procedimentos associados à imagem antes de liberá-la. Essa proteção cobre os procedimentos de interface registrados pelo Bridge. Outros callbacks, como os armazenados pelo próprio aplicativo, exigem que o aplicativo conserve a referência.

O teste guest compara os endereços estáticos de GetDC e BeginPath com GetProcAddress no módulo virtual e no provedor. Em seguida libera a referência explícita à COMCTL32, confere se os procedimentos mantiveram o módulo carregado e chama ImageList_Create por delay-load. Um observador do helper do MSVC compara o módulo e o endereço finais com a consulta explícita. A referência desktop usa a função consultada diretamente e pula as verificações específicas de retenção e redirecionamento do Bridge. O helper de delay-load também foi exercitado separadamente no PC com a COMCTL32 do Windows.

O [gerador de MMIO](Tools/Build-LiberNTMmio.py) compila a unidade mmio.c do LiberNT, derivada do Wine, e confere as 21 funções com winmm.spec. Com libernt-mmio.dll no perfil, os [imports por nome](Bridge/LiberNTMmio.inc) e as consultas via GetProcAddress usam o mesmo dono de HMMIO. Um override explícito de winmm.dll tem prioridade. Os demais serviços de WINMM conservam a resolução do aplicativo. A [adaptação](Tools/LiberNTMmio/compat.h) usa os handles de arquivo do guest e mantém as limitações de tamanho e deslocamento de LONG do código original. O MSVC ainda sinaliza conversões e comparações de tipos no fonte de MMIO. A validação cobre leitura RIFF em memória e arquivo, alinhamento de bloco ímpar, busca e fechamento. Escrita, IOProcs personalizados e reprodução de animações ainda precisam de validação.

O desktop virtual identifica a área do DesktopMode e compartilha o DC de tela do guest. A região de uma janela pode ser vazia, retangular ou composta. O Bridge conserva o recorte ao restaurar o DC, testa os pontos contra os furos e desconta a área ocupada por irmãos sobrepostos. As setas da classe ScrollBar respondem a SBM_ENABLE_ARROWS. A implementação de barras não cliente permanece parcial. GetKeyNameTextW testa a USER32 do host e usa nomes locais em inglês para as teclas conhecidas quando o host falha. DbgPrint encaminha a formatação a vDbgPrintEx do NT quando disponível.

As [DIBs indexadas](Bridge/GDI/IndexedDib.h) BI_RGB de 1, 4 e 8 bits usam uma tabela RGB e linhas alinhadas em DWORD. O buffer do aplicativo preserva os índices e a orientação. O MiniGDI sincroniza os pixels BGRA ao acessar o bitmap ou DC e em GdiFlush. Essa conversão percorre a imagem e pode ser cara para bitmaps grandes. A DIB de 32 bits continua compartilhando diretamente o buffer. CreateDIBSection ainda rejeita seções externas e DIB_PAL_COLORS.

Na raiz do repositório, após a geração de LiberNTGraphics, usar um prompt de ferramentas x64 do VS 2022 com LLVM no PATH. O [script](Tools/Build-LiberNTControls.ps1) gera os arquivos de trabalho em TEMP. O pacote x64 inclui o executável, o perfil e cinco DLLs. A inicialização de drive_c só copia arquivos ausentes. Uma pasta de teste já instalada pode conter binários de uma versão anterior.

```bat
cd Win32Bridge
pwsh -NoProfile -File Tools\Build-LiberNTControls.ps1 -Graphics GuestApps\Staged\LiberNTGraphics -Output GuestApps\Staged\LiberNTCombined
python Tools\Test-LiberNTCombined.py
```

Para comparar no Windows, usar uma saída separada. A opção `-NativeReference` liga os imports selecionados diretamente às DLLs privadas. No Xbox, o binário conserva os imports normais de USER32, GDI32 e WINMM para que a seleção seja feita pelo loader.

```bat
pwsh -NoProfile -File Tools\Build-LiberNTControls.ps1 -Graphics GuestApps\Staged\LiberNTGraphics -Output "%TEMP%\Bridge-cc-native-check" -NativeReference
python Tools\Test-LiberNTCombined.py --reference "%TEMP%\Bridge-cc-native-check"
"%TEMP%\Bridge-cc-native-check\LiberNTControls.exe"
```

No PC, a referência confirmou os caminhos das quatro dependências da COMCTL32 e das duas classes. Passaram MMIO, DIBs indexadas, desktop, teclado, scrollbar, região com furo, criação, coluna, texto, `LVN_INSERTITEM` reentrante, resize, `WM_PRINTCLIENT` e `NM_CUSTOMDRAW` por item, edição, cancelamento, destruição e recriação. O teste imprime o controle numa DIB de 32 bits antes e depois de remover o texto. Na referência, a área da legenda teve 213 pixels diferentes do fundo com texto e zero sem texto. A comparação exige apenas que o primeiro valor seja maior.

A comparação estática confirmou a mesma lista de imports após a seleção de 26 entradas da USER32, três da GDI32 e seis da WINMM. Dos 356 imports da COMCTL32, 14 dependiam apenas de candidatos de diagnóstico no levantamento inicial. Na versão atual, a auditoria encontrou candidatos no código ou em DLLs locais para todos. A referência usa janelas, DCs e serviços do Windows desktop. A auditoria confere perfis, exports locais e registros no código. A execução efetiva de cada operação continua dependendo do resolvedor e da implementação selecionada.

No Xbox, o teste automático fica em `C:\Windows\test_apps\LiberNTCombined\LiberNTControls.exe`. O resultado vai para `C:\Windows\test_apps\logs\LiberNTControls.log`. Consultar também `DLL OVERRIDE IAT` no log do runtime. A linha da COMCTL32 conta os endereços finais da IAT por imagem guest e as entradas de diagnóstico antes de DllMain. A execução combinada pelo Bridge ainda precisa de confirmação no console.

Para analisar a árvore completa sem compilar, usar `python Win32Bridge\Tools\Build-LiberNTGraphics.py --check --inventory inventario.json`. O relatório associa nomes `NtUser*` e `NtGdi*` aos fontes e arquivos de exports e aponta referências a estado compartilhado. A varredura inclui ramos condicionais inativos e pode incluir auxiliares locais. Ela não calcula a IAT efetiva nem uma porcentagem de compatibilidade.

Os algoritmos vêm do checkout local do LiberNT, derivado do ReactOS e do Wine. Os créditos e licenças de cada unidade permanecem nos respectivos fontes. O gerador destina-se a testes locais. Para distribuição é necessário observar as licenças das unidades utilizadas, incluindo a disponibilização dos fontes correspondentes e das adaptações.

### Janela nativa x64 no Xbox

Após o deploy x64 do shell, abrir **Configurações → Para desenvolvedores → Testar janela nativa**. O botão chama [RuntimeHost](RuntimeHost.cpp) diretamente e funciona independentemente dos binários em `drive_c`. O [protótipo](Bridge/HostWindowProbe.cpp) usa uma thread própria, uma classe temporária e as DLLs do processo host. Quando uma DLL está ausente, tenta carregá-la pelo nome com `LOAD_LIBRARY_SEARCH_SYSTEM32`. Todos os HWND, DCs e pincéis desse teste pertencem ao host.

1. Manter os logs habilitados para coletar o diagnóstico. Iniciar o teste e observar se a janela **Win32Bridge x64** aparece de fato sobre o shell. A janela solicita exibição sem tomar a ativação inicial.
2. Durante os cinco segundos de interação, clicar em **Test input**. O fundo deve passar a verde e o texto deve mudar para **Button received**. A mensagem automática `BM_CLICK` testa o caminho de notificação e repintura mesmo sem interação manual.
3. Aguardar o fechamento automático e conferir o resultado em Configurações. Verificar também se o shell responde ao controle e se a janela desapareceu. Salvar `LocalState\Win32Bridge-host-window.log` antes de repetir. Cada execução com logs habilitados substitui o arquivo anterior.

| Evidência | Interpretação |
| --- | --- |
| `RESULT PASS` | O host registrou a classe, criou a janela e o botão, processou pintura, resize e o clique automático, devolveu a cor esperada após o clique e concluiu a destruição e o cancelamento do registro da classe. |
| `autoClick=1` e `afterClick=1` | A fila entregou `BM_CLICK`, o procedimento recebeu `WM_COMMAND / BN_CLICKED` de forma reentrante e a repintura produziu a amostra esperada. |
| `interactiveClick=1` | O botão também notificou fora do clique gerado pelo teste. A confirmação visual e a interação do usuário complementam o resultado automático. |
| `PARTIAL` | A pintura completa ficou indisponível. O teste ainda tenta o ciclo de USER32 e registra falha no resultado geral. |
| `RESULT FAIL` | O resumo indica a primeira falha. As demais etapas disponíveis ficam no log, com o código Win32 quando a API o fornece. |
| Aviso de espera após 12 segundos | Consultar o último marcador no arquivo. O loop prevê mais dois segundos para fechar após pedir `WM_CLOSE`. Esse prazo depende do retorno das chamadas síncronas. Uma segunda tentativa simultânea retorna `BUSY`. |

Antes do fechamento automático, o teste pede ao procedimento padrão da janela que desenhe o cliente e os filhos via `WM_PRINT` em uma DIB de 32 bits. O procedimento usa a mesma rotina de desenho de `WM_PAINT` para responder a `WM_PRINTCLIENT`. O Bridge confere uma amostra de cor, copia os pixels BGRA e libera os objetos nativos. Configurações exibe o último quadro em um `WriteableBitmap`. A prévia é estática e o clique deve ser feito na janela original durante o teste.

O resultado `PREVIEW` é independente do teste de pintura direta. `buttonPixels=1` indica pixels diferentes do fundo na área do botão, cuja aparência deve ser conferida visualmente. Se o Xbox exibir somente a prévia, registrar esse detalhe junto com o resultado da janela nativa e o log. Fechar a janela manualmente antes dos cinco segundos pula a prévia.

O MSVC verificou a sintaxe x64 do código nativo e C++/CX. A comparação estática com o SDK cobriu 25 assinaturas do ciclo de janela e os tamanhos e campos relevantes de WNDCLASSEXW, PAINTSTRUCT e MSG. Build do pacote, apresentação da prévia e execução no Xbox pendentes.

### Verificação no Xbox

Após atualizar o binário x64 de SystemValidation pelo projeto Validation.vcxproj e incluí-lo em GuestApps/Staged/TestApps, abrir o app no guest. Comparar o log do teste com Win32Bridge-runtime.log desde o carregamento, incluindo as linhas anteriores ao primeiro clique.

1. **Hybrid USER32 and GDI32 geometry** verifica bordas, sobreposição e composição. Procurar HOST GEOMETRY para IntersectRect e CombineTransform separadamente. A seleção ocorre na resolução do import.
2. **Hybrid manual events, WAIT_ANY and mixed waits** verifica timeout, reset, prioridade do primeiro índice e espera mista. HOST WAIT registra o primeiro uso de cada caminho nativo na sessão ou falha da espera.
3. **Hybrid auto-reset, semaphore and atomic WAIT_ALL** verifica que um timeout não consome um evento nem um crédito do semáforo. Uma segunda thread usa um handle duplicado para acordar WAIT_ANY e WAIT_ALL. Procurar `native wake for auto-reset event or semaphore` e `WAIT_ALL native wake`.
4. **Hybrid read and copy-on-write views after close** verifica cursor, EOF, reposicionamento e isolamento de duas cópias após fechar arquivo e seção. Em FILE MAPPING, `retained read handle` informa o uso do handle retido. Procurar `native read-only file section`, `native copy-on-write file section` ou `stream-backed section` para identificar a rota.
5. **Hybrid shared writable sections and duplicate cursor** verifica a posição compartilhada entre handles duplicados, a visibilidade da escrita antes do flush entre duas seções independentes e a persistência após reabrir o arquivo. Procurar `FILE WRITE: retained StorageFile handle` e `FILE MAPPING: native shared writable file section`. O teste exige coerência mesmo que o dispositivo só ofereça a cópia por stream.

Repetir os testes em outra sessão. PASS com fallback valida o comportamento observado. Contabilizar uso nativo apenas com evidência de provedor. Sem log, marcar a seleção como indeterminada. Exercitar DrawEdge e DrawFrameControl no guest e comparar bordas, recorte e ajuste do retângulo com a referência nativa. HOST CONTROLS informa se a prova inicial passou. O resultado da prova habilita tentativas em chamadas elegíveis e a operação ainda pode usar o fallback.

No Windows x64 os cinco casos passaram isoladamente contra as APIs de referência. Provas isoladas dos auxiliares cobriram ausência e presença das DLLs, rejeição de arquivo diferente, duas vistas, escrita por handle, espera com dois consumidores, troca do membro pronto, fechamento durante WAIT_ALL, timeout e parada. A prova de pintura foi aprovada com USER32 e GDI32 disponíveis e caiu no fallback sem elas. Um ensaio nativo criou e descartou 512 superfícies temporárias sem aumento observado na contagem de objetos GDI. O MSVC verificou a sintaxe C++/CX dos arquivos alterados de pintura, loader, armazenamento e sincronização. Os cinco casos e o teste combinado de controles ainda precisam de execução integrada no Xbox.

O teste independente abaixo roda na pasta Win32Bridge com ferramentas x64. Ele cobre dois consumidores de espera, seleção e exclusão de provedores, aliases, timeout e cancelamento. O teste de arquivo abre um StorageFile com stream e handle simultâneos, verifica posições independentes, EOF, identidade, rejeição de proteções, offsets e isolamento de vistas privadas. As funções de espera e seção do SystemValidation também passaram isoladamente no Windows.

```bat
cl /nologo /EHsc /std:c++17 /I. /DUNICODE /D_UNICODE /Fe"%TEMP%\wb-test.exe" /Fo"%TEMP%\wb-test.obj" Tools\Test-HybridNt.cpp WindowsApp.lib
"%TEMP%\wb-test.exe"
cl /nologo /EHsc /std:c++17 /O1 /I. /DNOMINMAX /Fo"%TEMP%\\" /Fe"%TEMP%\wb-indexed.exe" Tools\Test-IndexedGdi.cpp Bridge\GDI\MiniGdi.cpp Bridge\GDI\DirectWriteText.cpp dwrite.lib
"%TEMP%\wb-indexed.exe"
```

## Por que a fronteira varia

O [PocketNT](https://github.com/everettjf/PocketNT/blob/main/docs/architecture.md) dá a cada processo Windows um processo Linux e entrega o carregamento a uma ntdll guest. Seu [subsistema gráfico](https://github.com/everettjf/PocketNT/tree/main/kernel/src/win32k) mantém os dados que USER32 e GDI32 leem diretamente. No Bridge, filhos guest podem rodar em threads do mesmo processo do shell. Um PID, heap padrão, diretório atual, ambiente, tabela de módulos ou encerramento do processo do host têm alcance maior que o pretendido pelo aplicativo. [GuestRuntime.cpp](Bridge/GuestRuntime.cpp) · [Comparação com PocketNT](PocketNT-architecture.md)

| Alternativa | Benefício | Limite | Decisão |
|---|---|---|---|
| Encaminhar DLLs inteiras do host pelo nome | Poucos adaptadores em bibliotecas autocontidas | Uma chamada com HWND, caminho, callback ou estado global pode operar sobre a sessão errada | Aprovar contratos completos por família |
| Carregar DLLs guest acima dos serviços virtuais | Preserva algoritmos, recursos e controles | Dependências transitivas e estado privado podem exigir serviços adicionais | Preferir para controles e bibliotecas com estado por aplicativo |
| Reproduzir o ambiente NT do PocketNT | Maior liberdade de escolha da pilha de sistema | Duplica serviços disponíveis e exige manter ABI privada por versão | Reservar para pesquisa independente |
| Combinar objetos nativos com identidade virtual | Aproveita memória, threads, arquivos, GPU e codecs do host | Exige regras explícitas de propriedade, fechamento e interoperabilidade | Base recomendada |

## Escolha do provedor

1. Resolver API sets e considerar a escolha explícita do aplicativo. Usar a mesma identidade para imports estáticos, delay-load, LoadLibrary e GetProcAddress. Fixar o provedor enquanto houver referências, classes, objetos COM ou callbacks vivos. A [política atual](Bridge/LibraryPolicy.h) ainda faz distinção entre cargas explícitas e estáticas para cinco DLLs. Auditar essa distinção antes de migrar objetos com estado.
2. Usar diretamente o host quando a função só consome valores ou quando todos os objetos envolvidos pertencem ao mesmo provedor. Exemplos existentes incluem as fábricas [XmlLite](Bridge/HostXmlLite.h) e [DirectWrite](Bridge/DirectX/GraphicsShims.cpp). Um IStream implementado pelo Bridge pode participar pelo contrato COM. Um token de arquivo do Bridge não é um HANDLE de arquivo do host.
3. Para recursos com identidade virtual, guardar o recurso nativo dentro do registro do objeto existente. Cada referência guest guarda direitos, herança e proteção contra fechamento. O objeto mantém o estado comum, o proprietário e as operações pendentes. Manter referência forte durante esperas e I/O. Liberar o recurso uma única vez ao concluir seu ciclo de vida. Preservar o mesmo objeto nas entradas Win32 e Nt*.
4. Quando a aplicação depende de uma implementação completa, executar a DLL guest com os serviços do Bridge. Uma vez criado um objeto, manter seu provedor até a destruição. Escolher o caminho alternativo antes da criação ou reiniciar a sessão de teste. Evitar alternar provedores entre chamadas de uma mesma operação.
5. Registrar a escolha, o motivo e a primeira falha. Separar módulo observado, export resolvido, operação correta e fluxo completo aprovado. O [inventário atual](Bridge/GuestRuntime.cpp) só examina módulos já carregados. A presença de uma DLL no PC ou na biblioteca de importação do SDK não comprova disponibilidade no Xbox.

## Destino por subsistema

| Subsistema | Trabalho do host | Estado do Bridge e condição de uso |
|---|---|---|
| Memória e heaps | VirtualAllocFromApp, HeapAlloc, proteção e liberação já usados | Rastrear regiões, dono, limites e consultas por processo. Alocar e liberar no mesmo heap. [RuntimeImage](Bridge/RuntimeImage.cpp) |
| Arquivos | Handles autorizados e I/O do sistema quando o caminho permitir | Traduzir drive_c, compartilhamento, nomes, posição, renomeação e delete-on-close. Conservar streams para itens cujo acesso depende de WinRT. [GuestStorage](Bridge/GuestStorage.cpp) |
| Seções | Mapear diretamente um arquivo elegível e conservar seções anônimas para memória privada | Identidade por arquivo aberto, proteção, nomes e vistas. Arquivos acessíveis só por stream alimentam uma cópia em seção anônima. [Kernel32Shims](Bridge/Kernel32Shims.cpp) |
| Threads e sincronização | Threads, temporizadores, pools e esperas quando todo o conjunto é compatível | TID, propriedade dos mutexes, abandono, APCs e integração com mensagens. Há uma ponte de eventos nativos em PrepareNativeEventWait. [GuestKernel](Bridge/GuestKernel.cpp) |
| Processos e loader | Escalonamento e primitivas de memória do host | PID, módulos, argv, ambiente, diretório, saída, referências e TLS guest. Conservar um loader guest para DLLs do aplicativo. [GuestModule](Bridge/GuestModule.cpp) |
| Registro | Persistência por arquivos, cache e sincronização | Hives, HKCU, HKLM, vistas, notificações e identidade do usuário continuam virtuais. |
| CRT e C++ | Matemática e operações de buffer com ABI comprovada | FILE, errno, locale, ambientes, destrutores e alocadores exigem estado coerente. Manter a família de runtime que criou o objeto. |
| COM, XML e imagens | Fábricas disponíveis, codecs WIC, parsing e serialização | Controlar ativação, apartamentos, lifetime e streams. Testar imagens em memória e arquivos virtuais pelo mesmo IStream. |
| USER32 e controles | Input, escalonamento e apresentação do host | HWND, menus, foco, filas e classes guest. Usar COMCTL32 como proprietária de controles, image lists e subclasses no mesmo processo guest. |
| GDI e composição | DirectWrite, Direct2D e GPU para operações equivalentes | MiniGDI mantém HDC, região, objetos, seleção, ROPs e DIBs. Sincronizar pixels antes de leitura ou operação de CPU. [MiniGDI](Bridge/GDI/MiniGdi.cpp) |
| Rede e criptografia | Stacks do host dentro das capacidades do pacote | Erros, ciclo de vida e cancelamento guest. Avaliar separadamente regras de rede, certificados e chaves disponíveis no dispositivo. |

## USER32 e GDI32 originais

Há duas possibilidades diferentes. A cópia do host conhece os objetos da sessão real. Uma operação com recursos inteiramente nativos pode funcionar se o dispositivo oferecer o contrato. Ela não reconhece automaticamente janelas e DCs do Bridge. A cópia de outra versão do Windows espera a ABI interna daquela versão, inclusive áreas compartilhadas e dados de thread. No Windows 7 estudado há chamadas diretas ao sistema dentro das próprias DLLs. Substituir imports resolve apenas parte da interação. [TEB e estabilidade de versões](https://learn.microsoft.com/en-us/windows/win32/api/winternl/ns-winternl-teb)

Priorizar a integração por superfícies ou streams. Conservar um único dono por janela, DC ou bitmap durante a operação e compartilhar resultados em formato documentado. O contrato [ID2D1GdiInteropRenderTarget](https://learn.microsoft.com/en-us/windows/win32/api/d2d1/nn-d2d1-id2d1gdiinteroprendertarget) é documentado para desktop. O caminho base no Xbox deve funcionar com MiniGDI e os backends gráficos já disponíveis. Uma segunda pilha USER32/GDI32 só se justifica se um experimento independente comprovar criação, reentrada, pintura, destruição e coexistência com o shell.

## Medições das DLLs locais

Contagem de entradas dos diretórios de importação de System32 com [Audit-GuestImports.py](Tools/Audit-GuestImports.py). As duas últimas colunas são subconjuntos do total. Os números servem para escolher experimentos e incluem chamadas que podem nunca ocorrer. Não medem compatibilidade funcional.

| Windows 7 x64 | Total | Adiadas | USER32 + GDI32 |
|---|---:|---:|---:|
| xmllite | 34 | 0 | 0 |
| version | 83 | 0 | 0 |
| windowscodecs | 195 | 13 | 17 |
| usp10 | 131 | 8 | 50 |
| riched20 | 305 | 29 | 183 |
| comctl32 | 397 | 0 | 262 |
| shlwapi | 443 | 141 | 108 |
| oleaut32 | 414 | 7 | 104 |
| comdlg32 | 584 | 87 | 191 |
| shell32 | 1986 | 812 | 360 |

A comctl32 v5 do LiberNT importa 158 funções USER32 e 74 GDI32. O perfil combinado redireciona um subconjunto por nome e preserva o restante da resolução do Bridge.

## Experimentos no Xbox, em ordem

1. **Controle de referência.** Registrar versão do dispositivo, build, inventário e provedor efetivo. Rodar SystemValidation com XmlLite e o IStream do Bridge. Exigir leitura de volta de A&B, fim de documento, fechamento e repetição em duas sessões. Testar WIC por stream com PNG e JPEG de pixels conhecidos. Confirmar transparência, dimensões, erros de arquivo inválido e liberação.
2. **Controles completos.** Comparar LiberNTControls no Bridge com a referência no PC. Conferir o primeiro erro de import ou callback, a identidade dos procedimentos e o encerramento. Ampliar a verificação para DPI, aparência na tela e comparação com os controles internos.
3. **Arquivo e seção nativos.** Começar por arquivo comum, local ao pacote, de leitura, sem escrita concorrente. Abrir pelo caminho já autorizado e usar a mesma descrição de arquivo durante a operação. Evitar uma segunda abertura incompatível com share modes. Testar duas vistas do mesmo arquivo, offsets alinhados, fim de arquivo, fechamento do handle antes das vistas e arquivo externo acessível só por stream. Comparar bytes, erro, latência e pico de memória com a cópia atual. Só depois incluir escrita, flush, locks e cancelamento. [CreateFile2FromAppW](https://learn.microsoft.com/en-us/windows/win32/api/fileapifromapp/nf-fileapifromapp-createfile2fromappw) · [CreateFileMappingFromApp](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-createfilemappingfromapp)
4. **Esperas.** Validar primeiro eventos manuais e esperas em objetos totalmente nativos. Uma espera mista deve usar um único coordenador. Dividir WAIT_ALL em duas esperas pode consumir um semáforo antes da hora. Testar timeout, auto-reset, mutex abandonado, APC, encerramento e ausência de congelamento da interface. [WaitForMultipleObjectsEx](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitformultipleobjectsex)
5. **Critério de promoção.** Repetir com dois guests simultâneos e depois do encerramento de um deles. Conferir ausência de interferência no shell, equivalência de resultados e erros, retenção de handles e memória em ciclos repetidos. Registrar mediana e percentil 95 no mesmo dispositivo e com a mesma carga. Habilitar por padrão só após aprovação funcional e benefício mensurável ou extensão de compatibilidade.

O carregamento nativo por [LoadPackagedLibrary](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-loadpackagedlibrary) depende do grafo de pacotes. Bibliotecas em pastas do usuário continuam sob o carregador guest. A execução x64 no processo do shell compartilha seu espaço de endereçamento. A virtualização dos serviços oferece compatibilidade e não estabelece uma fronteira de isolamento para código nativo.
