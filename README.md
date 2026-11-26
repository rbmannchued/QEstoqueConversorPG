# QEstoqueConversorPG

Programa simples (Qt 6 / C++) que converte o banco SQLite do QEstoqueLoja (`estoque.db`)
para PostgreSQL. Faz o mesmo que o script `converter-db.sh` + `pgloader`, mas funciona
no Windows e no Linux sem depender do pgloader, do `psql` nem do `sudo`.

## O que ele faz

1. (Opcional) Conecta como administrador (`postgres`) e cria o usuário e a database,
   define o dono e ajusta as permissões do schema `public` (igual ao script).
2. Lê a estrutura de todas as tabelas do SQLite e cria as tabelas no PostgreSQL com os
   **mesmos tipos que o pgloader gera** (conferido contra um banco gerado pelo `converter-db.sh`):
   - `INTEGER PRIMARY KEY AUTOINCREMENT` → `BIGSERIAL` (sequência ajustada para `MAX(id)`);
     `INTEGER PRIMARY KEY` sem AUTOINCREMENT → `BIGINT` sem sequência (ex.: `rascunho_venda`)
   - `INTEGER` → `BIGINT` (ou `REAL` se a coluna tiver valores decimais gravados)
   - `REAL/FLOAT/DOUBLE` → `REAL`
   - `DECIMAL(10,2)` → `NUMERIC(10,2)` (arredonda para 2 casas; valor que não cabe vira NULL)
   - `DATETIME/TIMESTAMP` → `TIMESTAMP WITH TIME ZONE` (hora interpretada no fuso do servidor)
   - `DATE` → `DATE` (aceita `dd/MM/yyyy`, `yyyy-MM-dd` etc.)
   - `TEXT/VARCHAR(n)` → `TEXT`, `BLOB` → `BYTEA`
   - `BOOLEAN` → `BOOLEAN` (0/1 → false/true). Não use INTEGER: o app grava essas colunas
     com `bool` do C++ e o PostgreSQL recusa `TRUE` numa coluna integer.
   - colunas conhecidas do QEstoqueLoja usam o tipo do **schema atual do app**
     (`sql-queries/migration12.sql`), mesmo que o arquivo SQLite seja antigo ou tenha
     passado pela migração 12 pela metade. Ex.: `notas_fiscais.tp_amb BOOLEAN` → `BIGINT`,
     senão o app dá erro ao emitir nota. Cada troca aparece no log.
   - os `NOT NULL` do SQLite não são mantidos (o pgloader também não mantém)
   - nomes de tabelas e colunas em minúsculo
3. Copia os dados em lotes, convertendo valores (ex.: `12,50` → `12.50`, datas
   brasileiras → ISO). Valores impossíveis de converter viram `NULL` e aparecem no log.
4. Cria índices, `UNIQUE` e chaves estrangeiras (com os nomes padrão `tabela_coluna_fkey`,
   os mesmos que a migração 12 do app procura). FKs que o SQLite deixou violar
   (registros órfãos) são ignoradas e listadas no log, como o pgloader faz.
5. Cria a tabela `schema_version (version integer)` com o valor do `PRAGMA user_version` do SQLite.
6. Confere a quantidade de linhas de cada tabela nos dois bancos.

Tudo é feito numa única transação: se der erro (ou se você cancelar), nada fica gravado
nas tabelas do PostgreSQL. O SQLite é aberto somente leitura.

## Compilar

Precisa do Qt 6 com os módulos Widgets e Sql (o driver QPSQL já vem no instalador oficial do Qt).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/QEstoqueConversorPG
```

Ou abra o `CMakeLists.txt` no Qt Creator.

No Linux (Debian/Ubuntu) o driver do PostgreSQL vem no pacote `libqt6sql6-psql`.

## Windows

O driver `qsqlpsql.dll` do Qt precisa da `libpq.dll` do PostgreSQL. Duas opções:

- **Na máquina que tem o PostgreSQL instalado**: o programa procura sozinho a pasta
  `C:\Program Files\PostgreSQL\<versão>\bin` e usa a `libpq.dll` de lá.
- **Em outra máquina**: depois do `windeployqt QEstoqueConversorPG.exe`, copie para a
  pasta do executável as DLLs da pasta `bin` do PostgreSQL: `libpq.dll` e as que ela usa
  (dependendo da versão: `libssl-3-x64.dll`, `libcrypto-3-x64.dll`, `libintl-9.dll`,
  `libiconv-2.dll`, `libwinpthread-1.dll`, `zlib1.dll`...).

Se aparecer "Driver not loaded", falta alguma dessas DLLs.

## Usando

1. Escolha o arquivo `estoque.db` (feche o QEstoqueLoja antes, para não copiar no meio de uma venda).
2. Informe o servidor (IP), porta, usuário, senha e nome da database que o QEstoqueLoja vai usar.
3. Deixe marcado "Criar usuário e database automaticamente" e informe a senha do `postgres`,
   ou desmarque se eles já existirem.
4. "Testar conexão" e depois "Converter".
5. No QEstoqueLoja, configure o banco PostgreSQL com os mesmos dados.

Para converter a partir de outro computador da rede, o servidor PostgreSQL precisa aceitar
conexões remotas (`listen_addresses` no `postgresql.conf` e uma linha no `pg_hba.conf`).

Rodar de novo na mesma database dá erro dizendo que as tabelas já existem, a não ser que você
marque "Substituir tabelas existentes", que APAGA essas tabelas e importa tudo de novo.
