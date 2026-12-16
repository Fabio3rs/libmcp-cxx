# Desenho e decisões dos protótipos

## Separação entre tipos, protocolo e transporte

`reflection.hpp` descreve os campos; `codec.hpp` gera schemas e converte valores;
`arguments.hpp` oferece argumentos nomeados. `server.hpp` liga os tipos dos
callbacks ao registro heterogêneo. `server.cpp` cuida do despacho JSON-RPC e do
ciclo de inicialização. Stdio e HTTP ficam em componentes próprios.

O core pode ser usado sem abrir socket nem tocar em stdin. A aplicação também
pode fornecer os streams ao transporte stdio. O adaptador HTTP recebe um servidor
cpp-httplib já criado e registra suas rotas, permitindo que o host controle
endereços, escuta, threads, TLS e outras rotas.

O decoder JSON-RPC classifica o envelope em request, notification, response ou
erro antes de encaminhar a operação. IDs preservam strings e todo o intervalo
dos inteiros signed e unsigned aceitos pelo parser. Initialize e tools/call
extraem campos conhecidos para tipos C++. As capabilities do cliente e os
argumentos da tool são payloads de extensão lidos por referência durante o
dispatch. O handshake legacy anuncia 2025-11-25 e a descoberta moderna anuncia as duas revisões. O registro
mantém descritores e anotações de tools em C++. A listagem serializa esses
descritores na fronteira e preserva os schemas JSON, inclusive extensões de
schemas fornecidos por consumidores. Tools, resources, Resource Templates e
prompts usam paginação por itens e bytes. Quando há mais entradas, o servidor
emite um cursor opaco vinculado ao contexto da listagem. O resultado de uma
tool carrega itens de texto, imagem, áudio, links e recursos incorporados
como tipos C++. Recursos incorporados distinguem texto e blob. As anotações
e os ícones são tipados, e `_meta` aceita objetos JSON para extensões. O servidor serializa
o resultado no despacho. A API de compatibilidade `ToolResult::json()` mantém
o retorno por referência e materializa a projeção sob demanda, o que permite
falhas de alocação na primeira chamada. `structuredContent` aceita objetos na revisão legacy e qualquer valor JSON na moderna.

O envelope de resposta distingue um resultado, um erro JSON-RPC remoto
com código e mensagem tipados, e um payload inválido. O cliente mantém
o campo dinâmico `error.data` ao propagar um erro remoto válido. Um
payload inválido gera um erro de protocolo e encerra o uso do transporte.

O cliente decodifica o resultado de inicialização no mesmo tipo interno
que o servidor serializa. Ele valida o objeto opcional `capabilities.tools`
e o booleano opcional `listChanged` antes de confirmar a sessão. O JSON
retornado por `initialize()` preserva campos de extensão e metadados.
Sem a capability `tools`, o cliente ainda pode usar `ping()`. Chamadas
de tools e descoberta retornam um erro de protocolo local antes de enviar
uma requisição.
[Schema MCP 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/schema#servercapabilities)

O estado da sessão registra a revisão negociada. Callbacks registrados com
argumentos explícitos, structs ou contratos podem receber `const RequestContext&`
como primeiro parâmetro, sem incluir o contexto no schema da tool. O contexto
expõe ID, revisão e `_meta` para a duração da chamada. O despacho mantém a
inicialização da revisão 2025-11-25. A revisão
[2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28) descreve
requisições autocontidas e negociação de capabilities por requisição, que
requerem um fluxo próprio além de mapear outra string de versão.

### Dados do cliente durante o dispatch

Nas duas revisões, o servidor rejeita requisições com `params._meta`
presente e de tipo diferente de objeto. Quando recebe `clientInfo`, exige
`name` e `version` textuais. Também verifica os tipos de `title`,
`description`, `websiteUrl` e a estrutura de `icons` quando presentes.
Campos adicionais continuam disponíveis no JSON original.

Um `initialize` válido copia os objetos JSON completos de `clientInfo` e
`capabilities` para um único `LegacyClientState` imutável. A sessão publica
esse estado com a revisão e a identidade antes de mudar para `initialized`.
`notifications/initialized` libera as operações em `ready`. Uma rejeição ou
tentativa duplicada preserva o estado anterior. A cópia de `Session` usada
para rollback ou trabalho concorrente compartilha esses dois objetos por
`shared_ptr<const ...>`. Outros membros, como callbacks do host e strings
de identidade, ainda podem ter custo de cópia. Cada conexão mantém sua sessão.

No fluxo moderno os ponteiros vêm diretamente dos campos reservados de
`params._meta`, inclusive quando o handler retoma uma operação. A ausência
de `clientInfo` deixa o ponteiro nulo. Nenhum valor é herdado da descoberta
ou da requisição anterior. O contexto mantém os ponteiros públicos originais
nas duas revisões. Uma view copiada continua emprestada pelo prazo do callback.
O snapshot tipado retém os campos de apresentação, inclusive os ícones bem
formados, e exige nome e versão textuais. `copy_json()` inclui as extensões. Nenhuma dessas cópias
retém callbacks, credenciais ou o token de cancelamento do contexto.

`ClientCapabilitiesView` aplica as mesmas regras usadas no despacho para
Tasks, Apps e pedidos de entrada. Um objeto de elicitation vazio admite
formulário. O SDK implementa elicitation por URL apenas em 2026-07-28.
No legado, uma rodada que exige URL é recusada antes do primeiro pedido
reverso, mesmo quando inclui formulários. A consulta genérica de extensão
lê o anúncio bruto, inclusive para IDs desconhecidos. As consultas específicas
consideram a revisão e o formato suportado. O host autoriza a operação.

### Metadados e instruções do servidor

`ServerMetadata` é a configuração canônica dos campos opcionais de
`Implementation` (título, descrição, site e ícones) e das instruções. O
construtor com modificadores, `configure`, `set_metadata` e `set_instructions`
alimentam o mesmo valor. `configure` aplica os modificadores a uma cópia fora
de locks e publica o resultado por `set_metadata`, de modo que um modificador
que lança exceção ou uma configuração inválida não altera o servidor. A
publicação usa `registry_mutex` e falha depois de `seal()` ou do primeiro
dispatch, inclusive em `ToolRegistration::while_serving`: o registro dinâmico
de tools não torna os metadados mutáveis. Depois disso o dispatch lê os
campos sem lock, pela mesma publicação que congela as demais configurações.

`ServerMetadata::meta` é o `_meta` da aplicação nos resultados de
`initialize` e `server/discover`; chaves reservadas pelo MCP são rejeitadas
na configuração, para que a aplicação não possa forjar `serverInfo` ou
campos de protocolo. `server_info_publication` escolhe entre o padrão da
especificação 2026-07-28, `serverInfo` em todo resultado, e
`discovery_only`, a configuração explícita que a mesma regra permite; o
`initialize` legado sempre o inclui porque o campo é obrigatório.

Os modificadores de texto são instâncias de `detail::PresentationText`,
parametrizado pelo campo e restrito por requires-expression ao tipo de
metadados que o possui. `server_args` e `client_args` reutilizam a mesma
implementação, e `server_args::Instructions` não satisfaz
`ClientMetadataModifier`, pois o cliente não tem instruções.

O servidor mantém o objeto `serverInfo` já construído. A resposta moderna
copia esse JSON para `_meta["io.modelcontextprotocol/serverInfo"]`; o
`initialize` legado e o `server/discover` usam os codecs de
`InitializeResult` e `DiscoverResult` em `src/protocol_messages.hpp`, que
são os únicos que escrevem `instructions`. O envelope comum moderno
(`resultType`, hints de cache e `_meta`) continua no caminho compartilhado
de sucesso do servidor. As instruções não acompanham chamadas e catálogos.

`clientInfo` e `serverInfo` compartilham o mesmo leitor de `Implementation`,
que valida `name`, `version`, os textos opcionais e a estrutura dos ícones nas
duas direções e nas duas revisões. As views públicas `ClientInfoView` e
`ServerInfoView` compartilham os acessores internos; elas continuam tipos
distintos para não alterar os símbolos exportados de `ClientInfoView`.

`ClientMetadata` segue as mesmas regras no `Client`: `configure` aplica
modificadores a uma cópia e `set_metadata` valida antes de publicar. A
configuração só é aceita antes da conexão, e o `clientInfo` escrito em
`initialize` e no `_meta` moderno usa o mesmo codec de `Implementation`.
Os requests modernos herdam o `clientInfo` completo gravado na descoberta.

O cliente valida o resultado de `initialize` ou de `server/discover` por
completo antes de publicar `server_info()` e `instructions()`. No legado, a
publicação ocorre depois do envio de `notifications/initialized`. Uma
descoberta rejeitada, uma nova tentativa ou o fallback para `initialize`
não deixam dados de uma tentativa anterior. Respostas posteriores não
substituem os valores registrados na conexão.

### Observação da inicialização

`Server::on_initialized` observa a transição de `initialized` para `ready`
em MCP 2025-11-25. A validação da notificação, da identidade da sessão e
da expiração precede a mudança de fase. A notificação pode omitir `params`
e `_meta`. Quando presentes, ambos devem ser objetos. Um marcador de revisão
moderna em `_meta` impede a transição legada. A descoberta moderna não cria
uma sessão. O `RequestObserver` continua recebendo somente requisições.

A configuração aceita um observer por servidor até `seal()` ou o início
do atendimento, inclusive no modo de registro dinâmico. A entrega é
síncrona e as exceções ficam isoladas. O HTTP publica a fase sob o mutex
da conexão e o libera antes de invocar a aplicação. A sessão pode receber
outra chamada antes do retorno do observer. Por isso, autenticação e
configuração obrigatória de recursos devem ocorrer antes da admissão.
O observer não segura o lock do registry. Os callbacks podem consultar
o servidor e devem respeitar a política de publicação do catálogo.
O host que chama `dispatch` diretamente permanece responsável por coordenar
sua sessão e por evitar reentrada sob locks próprios.

`SessionContext` expõe a revisão e views emprestadas dos objetos imutáveis
do handshake. Para dados persistentes, use `client().snapshot()` ou
`client().copy_json()`. A entrega não retém a sessão no host.

### Contrato de saída de tools dinâmicas

`ToolDefinition::output_schema(Json)` preenche uma saída ausente. Um valor
que não seja objeto gera `std::invalid_argument`. Uma tentativa de substituir
um schema já definido gera `std::logic_error` e preserva o original, inclusive
quando o SDK inferiu o envelope legado. O registro continua responsável
pela projeção por revisão e pela presença de dados estruturados no sucesso.
O mesmo contrato alcança o fallback e a conclusão de uma Task. O consumidor
faz a validação completa do valor contra o schema externo.

## Relação com os projetos existentes

Do GambiarraORM, os padrões úteis são listas de tipos, identificação de
`value_type`/modelo nos descritores, visita tipada e testes de faixa antes de
conversão numérica. Aqui a referência a um campo usa `T Classe::*`. Os objetos
são structs C++ comuns, e os nomes dos campos são strings próprias dos
descritores. Isso evita lifetime de metadados temporários.

O `type_list` e a iteração de tipos foram reexpressos como utilitários pequenos.
A API de acesso não leva junto dirty flags, conexão SQLite, armazenamento do
ORM, offsets para recuperar o objeto pai, regras de persistência ou gerador de
models. Os membros que a aplicação quer expor são registrados explicitamente.

Do etl2md-mcp, a separação conceitual aproveitada é protocolo comum separado de
tools de domínio e transporte por linhas. Este protótipo escreve um núcleo
pequeno para experimentar a API. Não extrai nem migra o código de ETL; não foi
alterado nenhum dos repositórios de origem. Uma migração futura manteria captura,
símbolos, consultas e artefatos dentro do etl2md e substituiria apenas sua camada
genérica pelo SDK validado.

De cpprequests/cxx_execute, a ideia de distribuição aproveitada é a possibilidade
de um mesmo consumidor receber as flags por CMake ou pkg-config. O catálogo do
initcpp poderia futuramente apontar para esse projeto com um alvo bem definido.
Não foram adicionadas entradas ao initcpp nem alterado o resolver do cxx_execute.

## Introspecção dos campos

A especialização de `mcp::reflect<T>` declara a sequência de descritores que
o codec usa para schema, leitura e escrita. Por exemplo, para consultar e
alterar o primeiro campo de uma struct refletida:

```cpp
static_assert(mcp::field_count_v<Search> > 0);
using FirstField = mcp::field_t<Search, 0>;
using FirstValue = mcp::field_value_t<Search, 0>;

const auto& descriptors = mcp::describe<Search>();
mcp::get_field<0>(search) = "C++";
```

`field_list_t<T>` lista os tipos dos descritores em ordem declarada.
`find_field_index<T, &T::member>()` devolve o índice do primeiro descritor
desse membro ou `std::nullopt`. O acesso e a visitação preservam as
qualificações e a categoria de valor do objeto. Uma tupla vazia descreve
um objeto com zero campos. Um descritor que aponta para um membro
incompatível com o objeto é rejeitado pelo Concept `Reflected`.

### Providers de reflexão estática

`mcp::field<&T::member>()` cria um descritor com `member_accessor`.
Um accessor alternativo declara `model_type`, `value_type` e uma função
estática `get` compatível com objetos mutáveis e constantes. O descritor
continua sendo o lugar para os nomes de protocolo, aliases, restrições,
defaults e políticas de entrada e saída. `mcp::accessed_field<Accessor>()`
constrói o descritor a partir de um accessor próprio.

Um provider por índice declara:

| Operação | Contrato |
| --- | --- |
| `model_type` | Tipo C++ que o provider expõe |
| `field_count` | Quantidade de campos em tempo de compilação |
| `get<I>(object)` | Retorna o campo do objeto, preservando a categoria de valor quando o backend a suporta |
| `name<I>()` | Nome estrutural opcional, conversível para `std::string_view` |

A especialização `mcp::reflect<T>` habilita o provider explicitamente.
`indexed_fields<Provider>()` cria o conjunto com os nomes inferidos.
`indexed_field<Provider, I>("nome_wire")` cria um descritor individual
com nome explícito. Esse descritor aceita as mesmas políticas que
`mcp::field`. Nomes do provider são copiados para o descritor. Referências
entre accessor e objeto obedecem ao lifetime do objeto fornecido.
Durante a visitação de um rvalue, cada accessor pode expor seu campo como
rvalue. Um accessor que expõe um campo por referência preserva os campos
independentes para as visitas seguintes. Accessors calculados podem
observar o estado atual do modelo após a movimentação de um campo.

Um futuro adaptador Boost.PFR pode mapear essas operações para
`tuple_size_v<T>`, `get<I>(object)` e, quando disponível, `get_name<I, T>()`.
O mesmo contrato pode ser implementado por código gerado ou por reflexão
nativa. O provider por índice usado nos testes exercita os mesmos codecs,
schemas e validadores dos descritores de ponteiro para membro.
[Operações do Boost.PFR](https://www.boost.org/latest/doc/html/reference_section_of_pfr.html)

### Construção explícita de objetos

Uma struct refletida pode definir `reflect<T>::construct(...)` para
construir um objeto imutável ou sem construtor padrão. A factory recebe
os valores dos campos de entrada na ordem dos descritores. Campos
`.output_only()` e `.ignored()` ficam fora da assinatura. O Reader
valida os valores, resolve aliases e aplica defaults antes de invocar
a factory. Ela pode validar invariantes entre campos com
`mcp::ValidationError`.

```cpp
struct Range {
    const int start;
    const int stop;
    explicit Range(int first, int last) : start(first), stop(last) {}
};

template<> struct mcp::reflect<Range> {
    inline static const auto fields = std::tuple{
        mcp::field<&Range::start>("start"),
        mcp::field<&Range::stop>("stop"),
    };
    static Range construct(int start, int stop) {
        if (start > stop) throw mcp::ValidationError("start must not exceed stop");
        return Range(start, stop);
    }
};
```

Sem uma factory compatível, a leitura usa construção padrão seguida
de atribuição dos campos de entrada. A escrita continua disponível
para tipos refletidos que só podem ser usados como saída.

### Restrições de campos e argumentos

`mcp::field` e `mcp::arg` compartilham metadados de nome, descrição,
omissão, default e limites. A entrada e a saída passam pela mesma regra
de limites usada para anunciar o contrato.

```cpp
mcp::field<&Query::limit>("limit").minimum(1).maximum(100).default_value(20)
mcp::arg<std::string>("query").min_length(1).max_length(120)
```

Os limites são inclusivos. Comprimento de texto conta pontos de código
Unicode. Uma propriedade anulável pode receber `null` independentemente
dos limites aplicáveis ao valor presente. O schema rejeita metadados com
limites inconsistentes ou defaults fora do contrato. Use as factories
`mcp::field` e `mcp::arg` para construir os descritores. Eles também
aceitam construção posicional, mas deixaram de ser agregados.

### Aliases de entrada

`mcp::field` e `mcp::arg` aceitam `.alias("nome_antigo")` para renomear
uma chave usada por clientes existentes. Uma chamada pode informar apenas
um nome para cada valor. O schema e o decoder rejeitam combinações de
nome canônico e alias, assim como dois aliases do mesmo campo. Campos
com default ou omissíveis aceitam que todas as grafias estejam ausentes.
A saída usa o nome canônico.

O alias recebe as mesmas restrições de tipo, faixa, nulidade e comprimento
que o nome canônico. A configuração rejeita aliases vazios ou que
coincidam com outro nome aceito na entrada.

### Contratos de entrada e saída

Use `mcp::schema<T>(mcp::SchemaDirection::Input)` para obter o contrato de
leitura e `mcp::schema<T>(mcp::SchemaDirection::Output)` para o contrato de
escrita. Uma consulta independente sem direção usa o contrato de entrada.
O registro tipado anuncia cada contrato na posição correspondente de
`tools/list`.

```cpp
mcp::field<&Record::credential>("credential").input_only()
mcp::field<&Record::status>("status").output_only()
mcp::field<&Record::internal>("internal").ignored()
```

`input_only()` permite a leitura da propriedade, mas a omite na escrita.
`output_only()` publica a propriedade na escrita e rejeita sua presença
na entrada. `ignored()` mantém o descritor disponível à introspecção C++
e exclui o campo dos dois contratos. Um nome pode pertencer a membros
distintos se aparecer uma única vez por direção.

Valores default são políticas de leitura. O contrato de saída marca
como obrigatórias as propriedades que o encoder sempre emite, inclusive
um membro comum com default de entrada. A direção se propaga para
schemas aninhados. Codecs customizados podem implementar
`schema(SchemaDirection)` para declarar contratos diferentes; a
assinatura `schema()` continua disponível para codecs existentes.

Cada chamada pública a `mcp::schema<T>()` inicia um documento, a menos
que já esteja sendo usada para gerar um subschema. Durante a geração,
revisitar um tipo ativo na mesma direção produz um `$ref` local. Os
schemas referenciados são publicados em `$defs` na raiz, com nomes
determinísticos para aquela travessia. Um tipo recursivo reaproveita a
mesma definição em outros campos do documento. As definições da entrada
e da saída são independentes.

O registro de tools monta o documento da saída incluindo o wrapper
`{"value": ...}` antes de inserir `$defs`. Assim, referências locais
continuam apontando para a raiz correta quando o resultado é uma
sequência ou outro tipo cujo schema não tem objeto na raiz.
[Referência de composição do JSON Schema](https://json-schema.org/understanding-json-schema/structuring)

## Readers e Writers de valores

`mcp::read_value<T>(reader)` e `mcp::write_value(writer, value)` acionam
um `codec<T>` com suporte ao backend informado. Os Concepts
`Decodable<T, Reader>` e `Encodable<T, Writer>` verificam os tipos de
retorno e as operações necessárias. O contrato fica em
`<mcp/value_io.hpp>`, que pode ser incluído sem headers JSON.

Para valores escalares, os codecs usam as operações
`read_boolean()`, `read_integer<T>()`, `read_number<T>()` e
`read_string()` e as operações correspondentes de escrita. O reader
de texto devolve uma `std::string` própria. O writer recebe uma
`std::string_view` válida durante a chamada.

O backend JSON continua aplicando as regras numéricas, os caminhos de
erro e a representação da API anterior. Um codec customizado pode
implementar `decode(Reader&)` e `encode(Writer&, const T&)`. As funções
JSON `mcp::decode` e `mcp::encode` usam esse contrato quando o codec
oferece apenas a interface por backend. As sobrecargas antigas que recebem
e devolvem `mcp::Json` continuam disponíveis. A geração de schema é
detectada separadamente por `SchemaProvider<T>`.

`std::optional<T>` usa `try_read_null()` para consumir null quando
presente e `write_null()` para produzi-lo. `std::vector<T>` e
`std::array<T, N>` leem sequencialmente com `begin_array()` e
`next_element()`. O reader pode informar o tamanho no início ou
devolver `std::nullopt` no caso de um stream sem contagem prévia.
Cada chamada a `next_element()` obtém um reader filho, com o caminho
da posição correspondente no backend JSON. O vetor usa o tamanho
informado para reservar memória. O array exige exatamente `N` itens
e publica `minItems` e `maxItems`.

O writer abre a sequência com a contagem de elementos, obtém cada
writer filho com `append_element()` e conclui com `end_array()`.
O filho é usado antes de avançar a sequência. Codecs legados que
recebem e devolvem `mcp::Json` também funcionam como elementos de
containers no backend JSON.

Objetos refletidos usam `begin_object()` e `next_member()` para ler
as propriedades na ordem em que chegam. Cada item fornece a chave e
um reader filho. A chave é usada antes de consumir o valor. O codec
rastreia os descritores já vistos para rejeitar duplicatas e aliases
simultâneos, e aplica defaults aos membros ausentes ao final. Na escrita,
usa `begin_object()`, `member(name)` e `end_object()`. Reader e writer
fornecem `path()` e `property_path(name)` para diagnósticos. Um reader
pode oferecer `peek_number()` para validar limites antes do arredondamento.

A navegação JSON fica no adaptador. Argumentos nomeados e structs
refletidas usam a mesma leitura de propriedades, incluindo aliases,
duplicatas, limites e defaults. Argumentos nomeados produzem uma tupla
ordenada pela declaração dos descritores, independentemente da ordem
dos nomes na entrada. Seus valores podem ser construídos pelo decoder
sem um construtor padrão.

`presence<T>` usa a mesma leitura de null dos opcionais. A escrita
permite null explícito e exige que um valor presente resulte em um
valor diferente de null. Um writer de presença expõe `is_null()` para
essa verificação e `path()` para o diagnóstico. A omissão de um valor
ausente é responsabilidade do codec de objeto. A fachada JSON continua
disponível para ambas as APIs.

### Tuplas, pares e mapas

`mcp::container_traits<T>` expõe a categoria estrutural de vetores,
arrays, tuplas, pares e mapas. O trait remove `const`, `volatile` e
referências externas ao container e preserva o tipo de cada elemento.
Use `extent` para arrays e produtos de tamanho fixo, `element_types`
para tuplas e pares, e `key_type` e `mapped_type` para mapas. A
disponibilidade de um codec continua sendo verificada por `Encodable`
e `Decodable`.

`std::tuple<Ts...>` e `std::pair<A, B>` usam arrays posicionais no JSON.
O comprimento deve coincidir com a aridade. O schema usa `prefixItems`
para as posições e `items: false` para impedir posições extras. Uma
tupla vazia aceita somente `[]`.
[JSON Schema 2020-12 para arrays](https://json-schema.org/understanding-json-schema/reference/array)

`std::map<std::string, T>` e `std::unordered_map<std::string, T>`
usam objetos JSON. O decoder copia a chave antes de ler o valor e
rejeita chaves equivalentes segundo o comparador do container.
`additionalProperties` publica o contrato de cada valor.
[JSON Schema para propriedades adicionais](https://json-schema.org/understanding-json-schema/reference/object#additionalproperties)

### Enums e variantes com tags

Especialize `mcp::enum_traits<E>::values` com uma tabela `constexpr`
de entradas `mcp::enum_entry{E::valor, "nome"}`. O codec publica
`type: string` e `enum`, e usa os mesmos nomes na leitura e na
escrita. Os nomes e valores da tabela devem ser únicos. Um valor C++
fora da tabela gera erro ao ser codificado.

Para `std::variant<Ts...>`, especialize `mcp::variant_tags<V>::names`
com um nome estável por alternativa, em ordem de índice. No JSON, a
variante usa `[tag, valor]`. O leitor escolhe a alternativa pela tag
antes de ler o valor. Isso permite variantes com tipos repetidos.
Uma alternativa `std::monostate` usa `null` como valor. O schema
combina as alternativas com `oneOf` e um `const` para cada tag.
[JSON Schema para alternativas exclusivas](https://json-schema.org/understanding-json-schema/reference/combining#oneof)

```cpp
enum class Mode { fast, reliable };

template<> struct mcp::enum_traits<Mode> {
    inline static constexpr std::array values{
        mcp::enum_entry{Mode::fast, "fast"},
        mcp::enum_entry{Mode::reliable, "reliable"},
    };
};

using Setting = std::variant<int, Mode>;

template<> struct mcp::variant_tags<Setting> {
    inline static constexpr std::array<std::string_view, 2> names{"number", "mode"};
};
```

Use `mcp::untagged_variant<Ts...>` para representar uma alternativa sem
tag. O JSON contém o valor diretamente. O codec do DOM tenta decodificar
o mesmo valor em cada alternativa e exige exatamente um sucesso.
Uma falha de validação permite tentar a alternativa seguinte. Uma
exceção inesperada continua sendo erro de execução. O schema usa
`oneOf` com os contratos das alternativas.

A saída precisa voltar à mesma alternativa quando lida. O SDK rejeita
uma saída ambígua ou uma variante cujos schemas de entrada e saída
sejam diferentes. Use tags para alternativas com projeções diferentes.
Para tipos que arredondam valores não nulos do wire para zero, o SDK
publica a faixa próxima a zero que é rejeitada por underflow. O schema e
o decoder usam o mesmo limiar para a seleção de uma alternativa.
Codecs personalizados usados em variantes sem tag devem publicar
restrições coerentes com o decoder e permitir leituras repetidas sem
efeitos externos.

### Modelo de schema e projeção JSON

`<mcp/schema.hpp>` define os nós tipados e o documento sem incluir
headers de JSON. `mcp::schema_model<T>(direction)` retorna um
`SchemaDocument` com a raiz e suas definições. O mesmo modelo está
disponível em `argument_pack::schema_model()`. O SDK constrói
escalares, objetos, sequências, alternativas e referências nessa
representação. `mcp::schema_json(document)` renderiza o documento e
`mcp::schema<T>()` mantém a interface que devolve JSON Schema.

Um codec pode fornecer o contrato tipado com
`static mcp::Schema make_schema(mcp::SchemaDirection)`. Codecs
existentes que implementam `schema()` ou `schema(SchemaDirection)`
continuam funcionando. O JSON arbitrário desses codecs é mantido
como uma extensão opaca, incluindo keywords desconhecidas.
Defaults de propriedades continuam sendo valores JSON verificados
pelo codec correspondente. Defaults de objetos aninhados usam a
projeção de entrada ao serem anunciados no schema. A renderização de referências locais
não consulta recursos externos.

## Política de conversão

| C++ | Schema | Regra de leitura |
| --- | --- | --- |
| `bool` | boolean | Apenas boolean JSON |
| Inteiro signed/unsigned | integer, minimum, maximum | Faixa verificada antes do cast |
| `float`, `double`, `long double` | number e limites | Apenas número finito dentro do alcance do destino e do backend |
| `std::string` | string | Texto com ownership; sem coerção de números |
| `std::optional<T>` | anyOf T/null | `nullopt` para null; ausência é política do campo |
| `std::vector<T>` | array/items | Conversão de cada elemento com caminho do índice |
| Struct registrada | object/properties/required | Campos desconhecidos rejeitados; somente descritores expostos |
| `codec<T>` especializado | Definido pela aplicação | Schema, decode e encode devem cumprir o mesmo contrato |

JSON Schema considera `2.0` um inteiro matemático. O decoder acompanha isso:
aceita números de ponto flutuante finitos sem parte fracionária, desde que estejam
na faixa segura do destino. Para evitar casts indefinidos em 64 bits, usa
intervalos com limite superior exclusivo em potência de dois. Isso evita o erro
de converter `UINT64_MAX` para double e obter, por arredondamento, `2^64`.

Tokens inteiros de JSON que cabem em int64/uint64 preservam sua precisão no
backend nlohmann. Frações/exponentes são armazenados como double; a biblioteca
não reconstrói dígitos perdidos nessa representação. Clientes baseados em
JavaScript também podem perder precisão além de `2^53-1`. Para IDs que precisem
transitar sem perda entre clientes, um tipo customizado representado como string
é uma decisão apropriada a avaliar por domínio.

Float→float pode arredondar. A conversão rejeita overflow e underflow que zere um
valor não nulo, mas não implementa decimal de precisão arbitrária. O schema
`number` expressa faixa; não expressa toda limitação de representação da máquina.

## Ausência, nullable e defaults

Descritores comuns são required por padrão, inclusive para `std::optional<T>`.
Um optional define a aceitação de null. `omittable()` define a aceitação de
ausência; nesse caso ausência/null colapsam em `nullopt`. Um default explícito é
aplicado apenas à ausência. Null não ativa default.

Na escrita, um optional omittable vazio normalmente não é emitido. Havendo um
default, a escrita de entrada e de saída emite null para preservar a
semântica num round trip. Um campo
optional required vazio é emitido com null. Campos internos não descritos ficam
fora do schema e da serialização.

Use `mcp::presence<T>` quando ausência e null tiverem significados
distintos. Campo ausente retorna `is_missing()`, null explícito retorna
`is_null()` e um valor concreto retorna `has_value()`. Para construir
esses estados em C++, use `presence<T>{}`, `presence<T>{nullptr}` e
`presence<T>{std::in_place, value}`, respectivamente.

Um campo ou argumento `presence<T>` aceita ausência por padrão. Use
`.require_presence()` sem default para exigir a chave. Um default continua
sendo aplicado somente quando a chave está ausente. Ao serializar um
objeto, a biblioteca omite um campo ausente permitido e escreve null
explicitamente. Fora de uma propriedade de objeto, um estado ausente
gera erro de serialização. O conteúdo de um estado presente precisa
serializar como um valor JSON diferente de null.

O decoder monta um objeto temporário inteiro antes de chamar o callback. Se o
último campo falhar, a operação da aplicação ainda não começou. Isso não oferece
rollback das alterações feitas pelo callback depois de invocado: essa política
pertence ao domínio da tool.

## Saída e erros

Retornos de structs cujo schema é object passam diretamente para
`structuredContent`. Em 2025-11-25, escalares, vetores e outros schemas são envolvidos em
`{"value": ...}`, de modo que outputSchema e structuredContent tenham o mesmo
objeto raiz. Em 2026-07-28 esses tipos usam o valor JSON diretamente. Um JSON null
continua presente como campo structuredContent. Há também conteúdo de texto com o JSON serializado. Retorno void
vira objeto vazio. Retorno `ToolResult` é o caminho manual e não infere
outputSchema.

`ValidationError` e `ToolError` carregam mensagens destinadas ao cliente e viram
`isError:true`. Exceções inesperadas recebem mensagem genérica. Erros de envelope,
método desconhecido ou nome de tool desconhecido são erros JSON-RPC. Uma chamada
de tool sem id não executa o callback.

O caminho raw não executa um validador universal do inputSchema declarado.
Quem o usa precisa validar sua entrada e saída; o exemplo `echo` faz isso de
forma explícita. O mesmo contrato vale para codecs customizados.

## Registro por assinatura

`server.tool("sum", mcp::args("a", "b"), sum)` usa os tipos da
assinatura de `sum` para construir os descritores de argumentos. Funções,
ponteiros de função e functors com um único `operator()` são inferíveis.
Os argumentos decodificados são valores próprios, entregues ao callback
por valor, por referência constante ou por referência rvalue conforme a
assinatura. A contagem de nomes deve coincidir com a de parâmetros.

Para registrar um método, passe o receptor e o ponteiro de membro:

```cpp
server.tool("add", "Atualiza o contador", mcp::args("delta"),
            std::make_unique<Counter>(), &Counter::add);
```

O servidor guarda o callback e o receptor por valor. Um `unique_ptr`
transferido mantém a instância sob ownership do registro. Um receptor
passado por `std::ref` ou ponteiro cru mantém ownership no chamador,
que precisa preservar a instância enquanto puder haver chamadas.
Use o registro explícito com `add_tool` para assinaturas genéricas ou
argumentos com metadados adicionais.

### Contratos autônomos e erros de domínio

Uma struct pode declarar `Input`, `Output`, `Error`, `name` e
`description` e ser registrada com `server.add_tool(MyTool{})`.
`Input = void` representa uma tool sem parâmetros. Use `Error = void`
quando o callback retorna `Output` diretamente. Um tipo de erro
declarado exige um retorno `std::expected<Output, Error>`. O Concept
`mcp::ToolContract` identifica os tipos e metadados compartilháveis.
`mcp::ToolImplementation<F, Contrato>` também confere a assinatura do callback.
Use `server.add_tool<Contrato>(callback)` quando a implementação estiver
separada. O cliente pode usar `client.call<Contrato>()` ou fornecer os
argumentos do contrato sem importar o callback.
As chamadas e bindings tipados exigem um encoder de entrada e um decoder
de saída para o cliente, inclusive nos membros dos codecs compostos.
`mcp::ToolInput` exige um schema de entrada e um decoder compatível com
o servidor, e `mcp::ToolOutput` exige um schema de saída e um encoder.
Esses Concepts verificam os campos participantes e os elementos dos codecs
compostos do SDK. Tipos recursivos passam pela mesma checagem, incluindo os
campos que aparecem ao lado de uma referência recursiva.
O registro aceita também `void` e saídas explícitas `ToolResult`.
Para resultados `std::expected`, o registro verifica o tipo de sucesso.
`mcp::make_tool(MyTool{})` também permite adicionar metadados ou compor
um grupo antes de publicar a tool.

```cpp
struct CheckQuota {
    using Input = QuotaRequest;
    using Output = QuotaInfo;
    using Error = mcp::ToolError;

    static constexpr auto name = "check_quota";
    static constexpr auto description = "Check available quota";

    std::expected<Output, Error> operator()(const Input& input) const;
};

server.add_tool(CheckQuota{});
```

`outputSchema` descreve o caso de sucesso. Um erro esperado retorna
o resultado MCP com `isError: true`. O conteúdo de `ToolError` é
explícito para o cliente. Para outro tipo de erro, especialize
`mcp::tool_error_traits<Error>::message(const Error&)` apenas com mensagens
públicas. Por padrão, o SDK envia a mensagem genérica de falha. O sucesso
de `std::expected<void, E>` produz um objeto vazio.

O suporte a `std::expected` depende de sua disponibilidade na biblioteca
padrão selecionada. As tools com retorno direto podem ser usadas também
com toolchains cujo `<expected>` não exponha o tipo.

### Metadados e grupos

`mcp::make_tool` prepara uma definição move-only que contém os schemas,
o callback e seus metadados. A definição pode ser preparada sem um
servidor. O registro acontece em `add_tool` ou `add_tools`.

```cpp
mcp::ToolGroup group;
group.add(mcp::make_tool("sum", mcp::args("a", "b"), sum)
    .title("Sum")
    .description("Add two integers")
    .read_only());
server.add_tools(std::move(group));
```

Use `ToolGroup::append` para compor grupos. Uma colisão de nome ou
definição inválida impede a publicação do grupo inteiro. A publicação
ocorre sob o lock que protege o registro e respeita seu congelamento.

`ToolAnnotations` permite declarar hints de leitura, efeitos destrutivos,
idempotência e interação com entidades externas. Valores booleanos
explícitos são publicados, inclusive `false`. Os hints são informações
para clientes. A aplicação continua responsável pelo comportamento e
pelas verificações de autorização.
[Referência do MCP 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/schema#toolannotations)

## Concorrência e limites de operação

No modo padrão, o primeiro dispatch congela e publica o registro. O lock de registro coordena
a publicação com os escritores e protege listagens enquanto ainda há
inscrições. Depois da publicação, buscas e listagens leem o mapa imutável sem
adquirir o lock do registro. As entradas permanecem vivas durante toda a vida
do servidor. O modo `ToolRegistration::while_serving` permite novas inserções,
mantém o lock compartilhado durante a busca e libera-o antes da invocação.

`ToolExecution::Serialized` é o padrão e serializa a invocação por tool.
`.execution(mcp::ToolExecution::Concurrent)` permite sobreposição entre sessões
quando a aplicação garante a segurança do callback e dos codecs que ele usa.
Callbacks distintos já podem ocorrer simultaneamente. O HTTP continua
serializando requisições dentro de uma mesma sessão. Dispatch recursivo de
uma tool serializada pode bloquear.

Um host pode passar `std::stop_token` ao dispatch. O callback pode observar o
pedido em `RequestContext::stop_token` e decidir como encerrar. O stdio com workers habilitados associa cada ID a um token
até a conclusão. A thread de leitura processa cancelamentos enquanto as
operações estão em execução. O padrão é o despacho sequencial.

As mensagens stdio e corpos HTTP têm limite padrão de 1 MiB e a análise JSON
limita a profundidade em 64 por padrão. Chaves repetidas são rejeitadas antes
do despacho. Os dois transportes têm um orçamento configurável por resposta.
No HTTP, o orçamento também cobre o enquadramento de cada evento SSE e
há um limite de operações POST em execução por transporte. O cancelamento de
callbacks em execução é cooperativo.

Cada limite mede a unidade cobrada pelo componente. DOMs já construídos,
cópias temporárias, metadados de containers, buffers do sistema e stacks
dos workers também contribuem para o RSS.

| Componente | Unidade e escopo do limite |
| --- | --- |
| Entrada e saída | Profundidade do JSON e bytes por mensagem stdio ou corpo HTTP. O limite de resposta do cliente acompanha a operação, incluindo respostas intermediárias nas rotas que fornecem contabilidade de bytes. |
| Admissão | Stdio limita contagem e bytes de frames concorrentes. HTTP limita POSTs admitidos por transporte e reserva vagas para operações que não são subscriptions. |
| Catálogo | O servidor limita itens e bytes do envelope por página. O cache de cursores tem contagem e orçamento próprios para o contexto armazenado. |
| MRTR | Por padrão, até 128 estados por servidor, validade de cinco minutos, 1 MiB por estado e 128 MiB agregados. O orçamento mede valores serializados e campos de correlação. Uma nova rodada remove estados expirados. A tentativa de retomar um estado expirado também o remove. |
| Tasks | Capacidade e TTL controlam a tabela por ID. `MaxResultBytes` limita o resultado serializado, e `MaxStoredBytes` soma resultados, erros, documentos de inputs, respostas recebidas e bytes das chaves emitidas. Handles externos podem manter essa carga após a remoção da tabela. |
| Subscriptions | Contagem de streams ativos no servidor e fila limitada por contagem e bytes de notificação por stream. A admissão HTTP também limita streams POST concorrentes por transporte. |
| Multimodal | A conversão para Base64 aumenta os bytes cobrados no JSON. O limite passado a `decode_bytes` refere-se à saída binária decodificada. A materialização do resultado pode ocorrer antes de o transporte verificar o envelope final. |
| Cache de validação OAuth | O cache opt-in limita o número de identidades verificadas por transporte, com TTL limitado pela validade da credencial. O tamanho das claims normalizadas depende da política do verificador do host. |

### Persistência de Tasks pelo host

`TaskStorage` e `TaskExecution` permitem um backend persistente sem
alterar o core. O registro durável precisa conservar o ID, a partição
de identidade, os scopes exigidos, a expiração, o estado, o resultado
e as chaves de input emitidas e consumidas. Operações por ID reaplicam
a autorização antes de devolver ou alterar o registro. A criação, a
atualização de respostas e as transições terminais devem ser atômicas
no backend, inclusive quando dois workers recebem a mesma conclusão.

O servidor só cria Tasks para chamadas de 2026-07-28 que anunciam a
extensão na própria requisição. Em 2025-11-25, o registro usa o fallback
mesmo que o cliente tenha incluído a extensão no `initialize`.

O servidor verifica o cancelamento antes de preparar e criar a Task e
novamente após obter o snapshot inicial. Se a requisição foi cancelada
durante a criação, pede ao provedor que cancele o registro ainda ativo.
Uma Task já parada ou fora de `working` também impede o início do trabalho.
Depois que o starter recebe o handle, o host deve observar o token da
Task e coordenar os efeitos de domínio com o cancelamento cooperativo.

Um `TaskHandle` mantém o objeto de execução local ao processo.
O handle entregue ao starter e suas cópias guardam a exigência de
conteúdo estruturado quando a tool anuncia `outputSchema`. A verificação
ocorre antes de publicar a conclusão no provedor. O host valida o valor
contra o schema e aplica o mesmo contrato ao reconstruir handles externos.
Um backend pode reconstruir esse objeto a partir da chave durável,
mas o stop token só sinaliza workers daquele processo. Entre processos,
o provedor precisa propagar o cancelamento por seu próprio mecanismo
e reconciliar tarefas em andamento com o executor de domínio após
reiniciar. A retenção de payload pode usar expiração no backend,
com precedência explícita sobre conclusões tardias. O exemplo de
provedor persistente fica adiado até haver um backend de aplicação
para exercitar essas garantias.

O store em memória determina o diagnóstico de conclusão sob o mesmo
lock que publica a transição. Assim, uma segunda conclusão concorrente
vê o estado já publicado, e a rejeição por orçamento deixa os dados
anteriores disponíveis. `TaskExecution::complete` continua com retorno
booleano para que provedores existentes mantenham sua interface.

### Lifecycle de continuações MRTR

O servidor mantém ownership do estado enquanto aguarda respostas. A
conclusão consome o token sob o lock de armazenamento e libera seu
orçamento, transferindo estado e respostas ao contexto da chamada. Uma
resposta parcial acima do orçamento é rejeitada antes de alterar o
estado. Interrupção da conexão pode ser seguida de retomada por outra
conexão com o mesmo contexto autenticado. Se o cliente abandonar a
operação sem enviar mais mensagens, a continuação vence pelo TTL e é
removida na próxima manutenção do armazenamento.

Um provider externo precisaria realizar correlação, atualização parcial
e consumo único como operações atômicas. O vínculo com método, alvo,
argumentos, metadata, identidade e número da rodada precisa sobreviver
à mudança de processo. O provider fica adiado até existir uma integração
que precise de retenção entre processos ou reinícios.

### Cache de resultados

O ponto de integração atual fica na aplicação, que recebe
`ToolListPage::cache_hint` ou lê `read_cache_hint(result)`. O SDK
exige um resultado moderno completo com TTL representável e scope
reconhecido. O consumidor usa apenas TTL positivo e combina o prazo
anunciado com seus limites locais de retenção e validade da identidade.

Uma chave de cache precisa identificar o endpoint efetivo e a revisão,
o método, os parâmetros efetivos (incluindo o cursor, quando presente)
e as capabilities e metadata que variam a resposta. Uma entrada privada
também precisa de partição de identidade, incluindo tenant, issuer,
subject, scopes e versão da política se afetarem a leitura. Use
identificadores da aplicação para a partição, sem gravar credenciais.
Mesmo com scope público, a aplicação pode manter a entrada privada
quando a resposta depende de contexto que ela não consegue representar.

Eventos de mudança de catálogo invalidam a descoberta e as páginas do
catálogo correspondente. Uma atualização de recurso invalida as
leituras daquela URI. Após perda de eventos, expiração de credencial
ou mudança de permissões, descarte as entradas atingidas antes de
reutilizar resultados. Se um cursor deixar de ser aceito, reinicie a
paginação e descarte as páginas encadeadas. Um resultado em trânsito
iniciado antes da invalidação não deve repovoar a partição invalidada.

Um provider futuro pode receber a chave normalizada, o resultado e o
prazo e oferecer busca, publicação e invalidação por partição. A
política de elegibilidade fica separada do armazenamento. O SDK
atualmente anuncia validade para descoberta, listagem e leitura de
recursos. A aplicação mantém controle integral do cache. O provider
fica adiado até haver um consumidor com política e backend concretos.

### Mutação do registry em runtime

O registry padrão sela a configuração antes de servir. O modo dinâmico
permite inserções conforme as regras de publicação existentes. Os
cursores guardam o tamanho do catálogo como geração, suficiente para
detectar inserções que alteram esse tamanho. Substituições de cardinalidade
igual exigiriam uma geração monotônica explícita por catálogo.

Uma futura publicação atômica deve validar a nova versão antes de
torná-la visível. Uma chamada que já selecionou sua definição mantém
schema, política de execução e ownership do callback dessa versão até
concluir. Novas chamadas selecionam a versão publicada e reaplicam as
regras de autorização da definição vigente. Uma continuação vinculada
a uma definição retirada precisa falhar de forma explícita ou continuar
sob a definição original após nova autorização. Ela jamais deve ser
executada por um substituto devido apenas a coincidência de nome.

A publicação deve invalidar cursores afetados e emitir a notificação
depois de tornar a nova versão visível, fora do lock de publicação.
Bindings clientes precisam refazer a descoberta após a invalidação
para recuperar o contrato atual. Atualização e remoção permanecem
adiadas até que um consumidor precise dessas semânticas.

No HTTP, o estado vive em memória. O TTL mede inatividade a partir da
conclusão do último POST da sessão, inclusive quando uma chamada dura
mais que o TTL. Não há continuidade
de sessão após reinício. O host pode fornecer um gerador de IDs. O padrão
usa `BCryptGenRandom` no Windows, `arc4random_buf` no macOS e
`std::random_device` com uma checagem de entropia nos demais hosts.
O exemplo é local e opera sem autenticação.
[BCryptGenRandom](https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/nf-bcrypt-bcryptgenrandom) ·
[arc4random_buf no macOS](https://keith.github.io/xcode-man-pages/arc4random.3.html)

O modo remoto exige opt-in, autenticação, allowlist de Host e TLS direto
ou terminação por proxy confiável. O SDK aplica as verificações do endpoint.
O host administra o listener e a configuração do proxy. O limite de operações
POST é por transporte, e a aplicação pode aplicar cotas por identidade.

## Cliente MCP

`mcp::Client` implementa initialize em 2025-11-25 e server/discover em 2026-07-28. O transporte
fornece operações de envio e recebimento, com uma requisição local em voo.
O adaptador `stdio_client_transport` recebe streams de um processo gerenciado
pela aplicação e reaproveita os limites de framing e parsing do servidor.
Na sondagem stdio, um temporizador escreve um único initialize se o processo
permanecer silencioso. A thread da chamada continua lendo o mesmo pipe.
Cada requisição usa um ID distinto, de modo que uma resposta tardia à descoberta
pode ser descartada antes ou depois da resposta de inicialização.

Chamadas pendentes em um executor externo usam uma fila ordenada por
deadline absoluto. A primeira operação com deadline futuro inicia a thread
compartilhada. O executor do host nunca precisa avançar a fila de timers.
A entrada guarda uma referência fraca à operação e é removida quando o
executor inicia o trabalho, o chamador cancela ou o cliente fecha. A
expiração retira a entrada e libera o mutex antes de concluir a operação.
Uma reivindicação atômica garante conclusão única nas corridas entre
executor, expiração e cancelamento.

Clientes e operações pendentes mantêm o scheduler vivo. Ao liberar a
última referência, o SDK solicita a parada da thread. Se a última
referência é liberada durante uma expiração, a própria thread mantém a
fila viva até sair. O callback de uma
expiração executa nessa thread e deve encaminhar trabalho demorado para
um executor da aplicação. Um temporizador do event loop do host
introduziria uma dependência desse loop para concluir futures em fila.

No HTTP moderno, o cliente lê as anotações `x-mcp-header` do catálogo e
exclui descritores inválidos da página. A primeira chamada dinâmica consulta
o catálogo se necessário. O servidor confere os caminhos de propriedades,
os tipos e os valores dos cabeçalhos antes do despacho. Uma divergência
retorna HTTP 400 com o código -32020. O cliente entrega esse erro ao chamador.
Uma nova listagem atualiza os descritores da conexão.

O registro também aceita schemas de saída dinâmicos com raiz escalar ou
composta. A listagem moderna devolve o schema original. A listagem legacy
envolve o valor em um objeto. Ponteiros JSON locais do schema acompanham a
mudança para `properties/value`, respeitando a base introduzida por um
`$id` aninhado. No despacho legacy, o texto serializado espelha esse mesmo
envelope. O autor da raw tool continua responsável pela validação do callback
contra o schema declarado.

`list_tools()` retorna uma página de descritores, com `next_cursor` para a
próxima chamada e os schemas recebidos preservados como JSON.
As páginas e os descritores preservam os metadados e as extensões do
servidor. A descoberta rejeita `_meta` e `annotations` fora do formato
de objeto e títulos ou descrições que não sejam strings.
`call_dynamic()`
devolve o resultado de wire, incluindo campos de extensão. O cliente verifica
os campos obrigatórios de texto, imagem, áudio, links e recursos incorporados.
Quando presentes, `_meta` do resultado e `_meta` e `annotations` de
blocos conhecidos devem ser objetos. Nos recursos incorporados, o cliente
também verifica se `_meta` é um objeto e `mimeType` é uma string, quando
presentes. As chaves de extensão desses objetos são preservadas.
Tipos de conteúdo desconhecidos permanecem acessíveis na resposta.
`call<Contrato>()`
codifica a entrada e decodifica `structuredContent` no tipo de saída declarado.
`encode_input()` serializa campos de entrada nas requisições, inclusive
em estruturas aninhadas. `decode_output()` valida os campos de saída sem aplicar
aliases ou defaults de entrada. Modelos imutáveis podem definir
`reflect<T>::construct_output(...)`; a construção de entrada pode ser
reutilizada quando as duas direções selecionam os mesmos campos. Codecs legados
usam suas funções JSON existentes. O resultado tipado carrega a resposta
completa para preservar conteúdo adicional e metadata.

`CallError` distingue falhas de transporte, protocolo, JSON-RPC, execução da
tool e validação do resultado. O cliente verifica IDs antes de aceitar
respostas e deixa de reutilizar a conexão depois de erros de transporte ou
de enquadramento JSON-RPC. O exemplo `mcp_stdio_client_demo` usa essa API
contra o servidor de exemplo C++ e o SDK oficial Python.

### Binding de uma tool remota

`client.list_tools(cursor)` devolve uma página com o cursor opcional
da próxima página. A resposta e o descritor de cada tool preservam os
metadados e os schemas arbitrários anunciados pelo servidor.

`client.bind<Entrada, Saida>("nome")` procura a tool nas páginas de
`tools/list`, rejeita cursores repetidos e devolve um objeto chamável que
mantém uma referência ao cliente.
Crie o binding a partir de um cliente lvalue e mantenha esse cliente vivo
enquanto usar o binding. `compatibility()` expõe a avaliação de entrada e
saída separadamente. O teste de entrada verifica se o contrato remoto aceita
os valores descritos pelo schema local. O teste de saída verifica se o
contrato local aceita os valores descritos pelo schema remoto.

A análise considera tipos simples, objetos com propriedades declaradas,
campos obrigatórios, subschemas `true` que aceitam qualquer valor e
propriedades adicionais (booleanas ou regidas por
um schema do subconjunto, como em mapas tipados), arrays homogêneos ou
com schemas por posição (`prefixItems`). A comparação também cobre limites
inclusivos e exclusivos de números, comprimento de strings e tamanho de arrays.
Para inteiros, os limites fracionários e exclusivos são convertidos ao
primeiro e ao último inteiro aceitos. O resultado é inconclusivo quando a
precisão disponível impede essa conversão.
Keywords de documentação e a ordem de campos obrigatórios não
alteram o resultado. Schemas ausentes, referências, composição e outros
recursos fora do subconjunto retornam `unknown`. Contratos demonstravelmente
incompatíveis geram `CallError::Kind::binding`.

Um binding inconclusivo continua disponível para chamadas. O cliente valida o
`structuredContent` recebido com o decoder C++ de saída a cada chamada.
Resultados envolvidos pelo SDK devem conter somente o campo `value`.
Metadados que acompanham o resultado permanecem acessíveis em `response`. A
compatibilidade descreve os schemas anunciados no momento da descoberta e o
subconjunto implementado da semântica de inclusão.
[JSON Schema Draft 2020-12](https://json-schema.org/draft/2020-12/json-schema-validation)

### Composição da API assíncrona

Futures e callbacks usam o mesmo exchange, decoder e mecanismo de
conclusão única. A conversão opcional de `CallOutcome<T>` para
`std::expected<T, std::exception_ptr>` ocorre após a conclusão e
mantém o objeto da exceção. O caminho síncrono continua direto.

Um awaitable teria de controlar a retomada inline, bem como a corrida
entre destruição do frame da corrotina e conclusão por worker,
cancelamento ou deadline. O loop da aplicação também precisa poder
escolher a thread de retomada. A integração atual oferece o callback
como ponto de adaptação ao scheduler do consumidor. Um awaitable
gerenciado pelo SDK fica adiado até haver um contrato de ownership
para frames suspensos.

### Observabilidade de runtime

O observador do dispatcher cobre os desfechos JSON-RPC e o stop token.
O observador do stdio concorrente mede fila, bytes dos frames e entrega
da resposta final. A aplicação configura cada callback antes de servir.
Os eventos carregam dados de contagem e tempo, sem IDs, parâmetros ou
credenciais. O relógio de fila só é consultado quando o observador está
habilitado.

Para HTTP, a admissão do SDK começa no handler. Espera no listener,
trabalho do proxy e escrita efetiva do socket pertencem ao host HTTP.
Uma medição futura de admissão deve marcar essa fronteira e distinguir
rejeição do transporte, decisão de autorização e finalização SSE.
Contadores de ocupação de Tasks e subscriptions fazem mais sentido
como snapshots opcionais dos respectivos stores, já que remoção por
TTL e conclusão externa podem ocorrer fora do dispatcher. Hits de
cache de resultados pertencem à aplicação que mantém esse cache.

### Ownership e concorrência

| API | Ownership e execução |
| --- | --- |
| `Server` e `Session` | O host mantém o servidor vivo durante o dispatch e coordena o acesso a cada sessão. Use sessões independentes para conexões independentes. A configuração e o registro estático precedem o atendimento. O modo dinâmico admite as inserções sincronizadas documentadas. |
| `ToolDefinition`, `ToolGroup` e `ToolResult` | Configure as definições e os grupos em uma thread antes de transferi-los ao servidor. A definição possui o callback registrado. Cópias de `ToolResult` compartilham a projeção JSON, construída sob demanda. A referência devolvida por `json()` depende do resultado que a possui. |
| `Client` | Um coordenador configura o cliente, inicia operações e chama `close()`. Cada chamada assíncrona usa seu exchange e ocupa uma vaga enquanto está em fila ou em execução. A conclusão é única. O executor pode executar inline. Cancelamento e expiração em fila podem entregar o resultado na thread que os sinaliza. |
| `BoundTool` | Mantém o contrato encontrado no binding e usa o `Client` original por referência a cada invocação. O cliente precisa sobreviver ao uso do handle. Chamadas seguem o mesmo contrato de coordenação do cliente. |
| `RequestContext` | O handler recebe referências à identidade, metadata e estado da requisição, válidas durante a chamada. Copie os dados e o `stop_token` necessários a um worker. Use os reporters de progresso e logging durante a requisição que criou o contexto. |
| `TaskHandle` e `TaskExecution` | Cópias compartilham a execução, inclusive com um callback externo. O store em memória sincroniza transições e snapshots do estado. Implementações próprias precisam coordenar chamadas concorrentes por handles e pelo dispatcher. Um estado terminal impede nova conclusão. |
| `TaskStore` | O store coordena o mapa de IDs e um worker de expiração. A expiração pode solicitar stop no worker ou na thread que abre uma Task e encontra uma entrada vencida. Cancelamento e destruição podem executar callbacks de stop na thread que iniciou a operação. Coordene a destruição fora desses callbacks. |
| `TaskStorage` | O servidor retém o provedor compartilhado. Operações por ID podem ocorrer em paralelo e recebem a identidade emprestada durante cada chamada. O provedor controla sua persistência, TTL e o pedido cooperativo de stop. |
| `HttpTransport` | O host conserva o listener durante o atendimento. Handlers montados retêm o servidor RPC e o estado do transporte. Configure o listener antes de aceitar conexões. Callbacks de autorização e subscriptions podem executar em paralelo. |
| `HttpClientTransport` | Os transportes retornados compartilham estado. Use um coordenador para operações do mesmo exchange. O cliente HTTP emprestado precisa sobreviver a todos os transportes derivados. O adaptador recebe ownership das conexões criadas pela factory, que pode ser chamada em paralelo. `cancel_in_flight()` pode ser chamado de outra thread para interromper o cliente HTTP subjacente. |
| Stdio | Mantenha os streams ou descritores emprestados vivos até o encerramento. `run_stdio` chama o dispatcher na thread leitora ou na fila de execução configurada. No caminho concorrente, o shutdown descarta trabalho pendente e aguarda workers ativos. Uma leitura bloqueante do host precisa devolver o controle para liberar a thread leitora. |
| `ClientTransport` customizado | O host mantém vivos os objetos emprestados pelo transporte. O `CallControl` pertence à chamada. Retenha seus callbacks e o ponteiro de orçamento somente durante o exchange. Para suporte assíncrono, a factory fornece um exchange independente ou multiplexa com correlação e cancelamento explícitos. |
| `OAuthCodeFlow` | Cada objeto representa uma tentativa. A aplicação serializa acesso, troca de código e destruição da tentativa. Após validar a correlação e preparar a troca, o fluxo consome a tentativa antes do pedido síncrono de tokens. |
| `OAuthCredentialStore` | O transporte retém o provedor por ownership compartilhado. Exchanges paralelos podem carregar credenciais simultaneamente. A aplicação coordena rotação, refresh e remoção com o armazenamento. |

A execução de tools serializadas usa um mutex por registro. O callback
executa na thread do dispatcher e uma chamada recursiva à mesma tool
serializada bloquearia nesse mutex. Tools configuradas como concorrentes
precisam sincronizar seu estado de aplicação. O stop token permite aos
callbacks cooperar com o cancelamento. Para encerrar um listener HTTP
com subscriptions, feche os streams pelo servidor antes de parar o
listener e aguarde o término das chamadas em voo antes de liberar
objetos emprestados.

Agende a próxima chamada no mesmo cliente para depois do retorno do
callback de conclusão. `close()` solicita cancelamento das operações e aguarda
a liberação dos exchanges. O callback de conclusão pode ainda estar em
execução quando `close()` retornar. Para despachar resultado a uma
interface Qt, poste a atualização ao event loop e preserve o receptor
até sua entrega. [Consumidor Qt](../examples/qt_consumer).

### Cliente Streamable HTTP

Com `MCP_ENABLE_HTTP=ON`, `HttpClientTransport` adapta um
`httplib::Client` para o mesmo cliente MCP. Ele envia uma mensagem por POST,
envia o cabeçalho da revisão negociada e reutiliza o ID de sessão fornecido
pelo servidor. Aceita respostas JSON e streams SSE que terminam no POST,
com limites configuráveis de bytes e profundidade JSON. `close()` encerra a
sessão por DELETE quando há um ID de sessão. Um HTTP 404 encerra localmente
a sessão, e um HTTP 405 é aceito como término local quando o servidor não
oferece DELETE.

O aplicativo mantém o cliente HTTP vivo, configura timeouts e TLS, e
mantém redirecionamentos desabilitados para o endpoint. Esse adaptador
síncrono usa os streams das respostas POST. Streams GET permanentes,
reconexão SSE por último ID de evento e chamadas iniciadas pelo servidor
que esperam uma resposta antes de concluir o POST requerem outro fluxo.
Notificações após a resposta final de um stream fechado são descartadas
quando a próxima requisição começa. Um evento final incompleto não conta
como resposta. O transporte disponibiliza eventos somente após validar
o corpo e os cabeçalhos da resposta. Um evento JSON malformado descarta
os eventos já lidos do mesmo POST.
[Streamable HTTP no MCP 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/basic/transports#streamable-http)

## Metadata gerada

A fronteira de um gerador é uma especialização C++ de `mcp::reflect<T>` com
`fields`, a mesma usada por descrições manuais. O gerador pode emitir
`field<&T::member>`, `accessed_field<A>` ou `indexed_field<P, I>`. Um frontend
baseado em Clang pode resolver nomes e membros antes de emitir esse código.
Um provider de reflexão da linguagem pode preencher a mesma tupla a partir de
descritores obtidos na compilação. Em ambos os casos, nomes no wire, aliases,
visibilidade e construtores de hidratação continuam explícitos.

O modelgen do GambiarraORM separa o frontend do schema que ele preenche e
dos geradores que o consomem. O Protobuf também separa a entrada do gerador
do código gerado, com descritores passados ao plugin. A prova de conceito
deste SDK aplica essa separação com estruturas locais `Model` e `Field`,
validação e emissão C++. [Modelgen do GambiarraORM](https://github.com/Fabio3rs/GambiarraORM/tree/main/modelgen) ·
[API de plugin do Protobuf](https://protobuf.dev/reference/cpp/api-docs/google.protobuf.compiler.plugin.pb/)

```sh
cmake -S . -B build/metadata -DMCP_BUILD_METADATA_GENERATOR=ON
cmake --build build/metadata --target mcp_metadata_gen
build/metadata/mcp_metadata_gen tests/metadata/record.json > record_metadata.hpp
```

O gerador usa metadata JSON explícita para um tipo C++ já declarado. O
arquivo gerado deve ser incluído depois da declaração do tipo, de `<tuple>`,
`<string_view>` e do header de reflexão ou de `import mcp;`. O compilador
verifica os ponteiros para membros e a validade de cada política para o
tipo real. Os testes geram esse arquivo no build e usam a mesma saída em
consumidores por header e por módulo. Nenhum frontend de AST é necessário
para compilar ou usar o SDK.
