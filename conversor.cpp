#include "conversor.h"

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QSqlRecord>
#include <QFileInfo>
#include <QDateTime>
#include <QRegularExpression>
#include <QUuid>
#include <QElapsedTimer>
#include <QSet>
#include <QMap>
#include <cmath>
#include <algorithm>

namespace {

struct ErroConversao {
    QString msg;
};

// Quantas linhas vão em cada INSERT ... VALUES (...), (...), ...
constexpr int LINHAS_POR_INSERT = 500;
// Quantos exemplos de valores problemáticos mostrar por coluna
constexpr int MAX_EXEMPLOS_AVISO = 3;

QString ident(const QString &nome)
{
    QString n = nome;
    n.replace('"', "\"\"");
    return '"' + n + '"';
}

QString literal(const QString &s)
{
    QString r = s;
    r.remove(QChar(0)); // PostgreSQL não aceita byte nulo em texto
    r.replace('\'', "''");
    return '\'' + r + '\'';
}

bool ehInteiroVariant(const QVariant &v)
{
    switch (v.typeId()) {
    case QMetaType::Int: case QMetaType::UInt:
    case QMetaType::LongLong: case QMetaType::ULongLong:
    case QMetaType::Long: case QMetaType::ULong:
    case QMetaType::Short: case QMetaType::UShort:
        return true;
    default:
        return false;
    }
}

bool ehRealVariant(const QVariant &v)
{
    return v.typeId() == QMetaType::Double || v.typeId() == QMetaType::Float;
}

// Normaliza texto numérico vindo do SQLite: "12,50" -> "12.50", "1.234,56" -> "1234.56",
// "1,234.56" -> "1234.56", "R$ 10" -> "10". Retorna vazio se não for número.
QString normalizarNumero(QString s)
{
    s = s.trimmed();
    s.remove("R$", Qt::CaseInsensitive);
    s.remove(' ');
    s.remove(QChar(0x00A0));
    if (s.isEmpty())
        return {};

    const int ultVirgula = s.lastIndexOf(',');
    const int ultPonto = s.lastIndexOf('.');
    if (ultVirgula >= 0 && ultPonto >= 0) {
        if (ultVirgula > ultPonto) { // 1.234,56
            s.remove('.');
            s.replace(',', '.');
        } else {                     // 1,234.56
            s.remove(',');
        }
    } else if (ultVirgula >= 0) {
        if (s.count(',') == 1)
            s.replace(',', '.');
        else
            s.remove(',');
    }

    static const QRegularExpression re(R"(^[-+]?(\d+\.?\d*|\.\d+)([eE][-+]?\d+)?$)");
    if (!re.match(s).hasMatch())
        return {};
    return s;
}

QString formatarDouble(double d, int precisao)
{
    return QString::number(d, 'g', precisao);
}

QDate parseData(const QString &texto)
{
    const QString s = texto.trimmed();
    static const QStringList formatos = {
        "yyyy-MM-dd", "dd/MM/yyyy", "d/M/yyyy", "dd-MM-yyyy", "d-M-yyyy",
        "yyyy/MM/dd", "dd.MM.yyyy", "yyyyMMdd"
    };
    for (const QString &f : formatos) {
        QDate d = QDate::fromString(s, f);
        if (d.isValid())
            return d;
    }
    // talvez venha com hora junto
    if (s.size() > 10) {
        QDate d = parseData(s.left(10));
        if (d.isValid())
            return d;
    }
    return {};
}

QDateTime parseDataHora(const QString &texto)
{
    QString s = texto.trimmed();
    static const QStringList formatos = {
        "yyyy-MM-dd HH:mm:ss", "yyyy-MM-dd HH:mm:ss.zzz", "yyyy-MM-dd HH:mm",
        "yyyy-MM-ddTHH:mm:ss", "yyyy-MM-ddTHH:mm:ss.zzz", "yyyy-MM-ddTHH:mm",
        "dd-MM-yyyy HH:mm:ss", "dd-MM-yyyy HH:mm", "dd/MM/yyyy HH:mm:ss", "dd/MM/yyyy HH:mm",
        "yyyy/MM/dd HH:mm:ss",
    };
    for (const QString &f : formatos) {
        QDateTime dt = QDateTime::fromString(s, f);
        if (dt.isValid())
            return dt;
    }
    // ISO com fuso (ex.: 2025-07-28T09:57:18-03:00) - mantém a hora "de parede"
    QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
    if (!dt.isValid())
        dt = QDateTime::fromString(s, Qt::ISODate);
    if (dt.isValid())
        return dt;
    // só a data
    QDate d = parseData(s);
    if (d.isValid())
        return QDateTime(d, QTime(0, 0));
    return {};
}

QDateTime dataHoraDeNumero(double x)
{
    if (x > 2000000.0 && x < 3000000.0) // dia juliano (função julianday() do SQLite)
        return QDateTime::fromMSecsSinceEpoch(qint64((x - 2440587.5) * 86400000.0), Qt::UTC);
    if (std::fabs(x) > 1e11) // milissegundos
        return QDateTime::fromMSecsSinceEpoch(qint64(x), Qt::UTC);
    return QDateTime::fromSecsSinceEpoch(qint64(x), Qt::UTC);
}

// Sem fuso = hora local do servidor (como o pgloader faz com o texto do SQLite).
// Se o valor veio com fuso (ISO com -03:00) ou de um número (UTC), o fuso é mantido.
QString formatarDataHora(const QDateTime &dt)
{
    QString s = dt.toString(dt.time().msec() != 0 ? "yyyy-MM-dd HH:mm:ss.zzz" : "yyyy-MM-dd HH:mm:ss");
    if (dt.timeSpec() == Qt::UTC || dt.timeSpec() == Qt::OffsetFromUTC) {
        const int off = dt.offsetFromUtc();
        s += QString("%1%2:%3").arg(off < 0 ? '-' : '+')
                 .arg(std::abs(off) / 3600, 2, 10, QChar('0'))
                 .arg((std::abs(off) % 3600) / 60, 2, 10, QChar('0'));
    }
    return s;
}

class ConexaoTemporaria
{
public:
    explicit ConexaoTemporaria(const QString &driver)
        : m_nome("conv_" + QUuid::createUuid().toString(QUuid::WithoutBraces))
    {
        m_db = QSqlDatabase::addDatabase(driver, m_nome);
    }
    ~ConexaoTemporaria()
    {
        if (m_db.isOpen())
            m_db.close();
        m_db = QSqlDatabase();
        QSqlDatabase::removeDatabase(m_nome);
    }
    QSqlDatabase &db() { return m_db; }

private:
    QString m_nome;
    QSqlDatabase m_db;
};

QString erroDriverPg(const QSqlDatabase &db)
{
    if (!QSqlDatabase::isDriverAvailable("QPSQL"))
        return "O driver QPSQL (PostgreSQL) do Qt não está disponível nesta instalação.";
    if (!db.isValid() || db.lastError().text().contains("not loaded", Qt::CaseInsensitive))
        return "Não foi possível carregar o driver QPSQL. No Windows, verifique se a libpq.dll "
               "(e as DLLs que acompanham ela, da pasta bin do PostgreSQL) estão junto do "
               "executável ou no PATH.";
    return {};
}

void abrirPg(QSqlDatabase &db, const QString &host, int porta, const QString &banco,
             const QString &usuario, const QString &senha)
{
    if (QString e = erroDriverPg(db); !e.isEmpty())
        throw ErroConversao{e};
    db.setHostName(host);
    db.setPort(porta);
    db.setDatabaseName(banco);
    db.setUserName(usuario);
    db.setPassword(senha);
    db.setConnectOptions("connect_timeout=10");
    if (!db.open()) {
        if (QString e = erroDriverPg(db); !e.isEmpty())
            throw ErroConversao{e};
        throw ErroConversao{QString("Falha ao conectar no PostgreSQL (%1@%2:%3/%4): %5")
                                .arg(usuario, host).arg(porta).arg(banco, db.lastError().text())};
    }
}

} // namespace

// ---------------------------------------------------------------------------

Conversor::Conversor(const ParametrosConversao &p, QObject *parent)
    : QObject(parent), m_p(p)
{
}

QString Conversor::testarConexao(const ParametrosConversao &p, QString *versaoServidor)
{
    try {
        ConexaoTemporaria c("QPSQL");
        if (p.criarUsuarioEBanco)
            abrirPg(c.db(), p.host, p.porta, "postgres", p.adminUsuario, p.adminSenha);
        else
            abrirPg(c.db(), p.host, p.porta, p.database, p.usuario, p.senha);
        QSqlQuery q(c.db());
        if (q.exec("SELECT version()") && q.next() && versaoServidor)
            *versaoServidor = q.value(0).toString();
        return {};
    } catch (const ErroConversao &e) {
        return e.msg;
    }
}

void Conversor::exec(QSqlDatabase &db, const QString &sql)
{
    QSqlQuery q(db);
    if (!q.exec(sql)) {
        throw ErroConversao{QString("Erro executando SQL:\n%1\n\n%2")
                                .arg(sql.left(500), q.lastError().text())};
    }
}

void Conversor::verificarCancelamento()
{
    if (m_cancelado)
        throw ErroConversao{"Conversão cancelada pelo usuário."};
}

void Conversor::executar()
{
    QElapsedTimer timer;
    timer.start();

    try {
        // ---------------- origem ----------------
        QFileInfo fi(m_p.arquivoSqlite);
        if (!fi.exists() || !fi.isFile())
            throw ErroConversao{"Arquivo SQLite não encontrado: " + m_p.arquivoSqlite};
        if (m_p.usuario.isEmpty() || m_p.database.isEmpty())
            throw ErroConversao{"Informe o usuário e o nome da database de destino."};

        ConexaoTemporaria src("QSQLITE");
        src.db().setDatabaseName(fi.absoluteFilePath());
        src.db().setConnectOptions("QSQLITE_OPEN_READONLY");
        if (!src.db().open())
            throw ErroConversao{"Não foi possível abrir o SQLite: " + src.db().lastError().text()};

        {
            QSqlQuery q(src.db());
            if (!q.exec("PRAGMA integrity_check") || !q.next())
                throw ErroConversao{"O arquivo não parece ser um banco SQLite válido: " + q.lastError().text()};
            if (q.value(0).toString() != "ok")
                emit log("ATENÇÃO: o PRAGMA integrity_check do SQLite reportou problemas: "
                         + q.value(0).toString());
        }

        emit log("Lendo estrutura do SQLite: " + fi.absoluteFilePath());
        lerSchemaSqlite(src.db());
        emit log(QString("Encontradas %1 tabelas, %2 linhas no total. Versão do schema (user_version): %3")
                     .arg(m_tabelas.size()).arg(m_totalLinhas).arg(m_userVersion));

        // ---------------- usuário / database ----------------
        if (m_p.criarUsuarioEBanco)
            prepararUsuarioEBanco();

        verificarCancelamento();

        // ---------------- destino ----------------
        ConexaoTemporaria dst("QPSQL");
        emit log(QString("Conectando em %1:%2/%3 como %4...")
                     .arg(m_p.host).arg(m_p.porta).arg(m_p.database, m_p.usuario));
        abrirPg(dst.db(), m_p.host, m_p.porta, m_p.database, m_p.usuario, m_p.senha);
        exec(dst.db(), "SET client_encoding = 'UTF8'");
        exec(dst.db(), "SET standard_conforming_strings = on");

        verificarTabelasExistentes(dst.db());

        // Tudo numa transação só: se algo der errado, o banco de destino fica como estava.
        if (!dst.db().transaction())
            throw ErroConversao{"Não foi possível iniciar transação: " + dst.db().lastError().text()};

        try {
            if (m_p.substituirTabelas) {
                for (const Tabela &t : std::as_const(m_tabelas))
                    exec(dst.db(), "DROP TABLE IF EXISTS " + ident(t.nome) + " CASCADE");
                exec(dst.db(), "DROP TABLE IF EXISTS schema_version CASCADE");
            }

            for (const Tabela &t : std::as_const(m_tabelas))
                criarTabela(dst.db(), t);

            for (const Tabela &t : std::as_const(m_tabelas)) {
                copiarDados(src.db(), dst.db(), t);
                verificarCancelamento();
            }

            emit log("Criando índices e ajustando sequências...");
            for (const Tabela &t : std::as_const(m_tabelas)) {
                criarIndices(dst.db(), t);
                ajustarSequencias(dst.db(), t);
            }

            emit log("Criando chaves estrangeiras...");
            for (const Tabela &t : std::as_const(m_tabelas))
                criarChavesEstrangeiras(dst.db(), t);

            gravarSchemaVersion(dst.db(), m_userVersion);
            verificarCancelamento();

            if (!dst.db().commit())
                throw ErroConversao{"Erro no COMMIT: " + dst.db().lastError().text()};
        } catch (...) {
            dst.db().rollback();
            emit log("Transação desfeita (ROLLBACK). Nenhuma alteração foi gravada nas tabelas.");
            throw;
        }

        for (const Tabela &t : std::as_const(m_tabelas))
            QSqlQuery(dst.db()).exec("ANALYZE " + ident(t.nome));
        conferirContagens(dst.db());

        QString resumo = QString(
                             "Conversão concluída em %1 s.\n\n"
                             "Servidor: %2:%3\nDatabase: %4\nUsuário: %5\n"
                             "Tabelas: %6\nLinhas copiadas: %7\nVersão do schema: %8\n"
                             "Valores ajustados/descartados: %9\nChaves estrangeiras ignoradas: %10")
                             .arg(timer.elapsed() / 1000.0, 0, 'f', 1)
                             .arg(m_p.host).arg(m_p.porta)
                             .arg(m_p.database, m_p.usuario)
                             .arg(m_tabelas.size()).arg(m_linhasCopiadas).arg(m_userVersion)
                             .arg(m_totalAvisos).arg(m_fksIgnoradas);
        emit log("==============================");
        emit log(resumo);
        emit log("==============================");
        emit progresso(1000, 1000);
        emit terminou(true, resumo);
    } catch (const ErroConversao &e) {
        emit log("ERRO: " + e.msg);
        emit terminou(false, e.msg);
    } catch (const std::exception &e) {
        emit log(QString("ERRO inesperado: ") + e.what());
        emit terminou(false, e.what());
    }
}

// ---------------------------------------------------------------------------
// Leitura do SQLite

// Tipos das colunas no schema ATUAL do QEstoqueLoja (sql-queries/migration12.sql + vendas2 v12).
// Bancos antigos, ou em que a migração 12 do SQLite falhou no meio, ainda têm tipos velhos
// (ex.: notas_fiscais.tp_amb BOOLEAN). O app grava esses campos conforme o tipo atual
// (tp_amb como inteiro), então o PostgreSQL precisa ter o tipo atual, não o do arquivo.
static QString tipoCanonicoQEstoque(const QString &tabela, const QString &coluna)
{
    static const QHash<QString, QString> tipos = {
        {"clientes.id", "INTEGER"},
        {"clientes.nome", "TEXT"},
        {"clientes.email", "TEXT"},
        {"clientes.telefone", "TEXT"},
        {"clientes.endereco", "TEXT"},
        {"clientes.cpf", "TEXT"},
        {"clientes.data_nascimento", "DATE"},
        {"clientes.data_cadastro", "DATETIME"},
        {"clientes.eh_pf", "BOOLEAN"},
        {"clientes.numero_end", "VARCHAR(10)"},
        {"clientes.bairro", "TEXT"},
        {"clientes.xmun", "TEXT"},
        {"clientes.cmun", "TEXT"},
        {"clientes.uf", "VARCHAR(3)"},
        {"clientes.cep", "TEXT"},
        {"clientes.indiedest", "INTEGER"},
        {"clientes.ie", "TEXT"},
        {"clientes.adicionado_em", "DATETIME"},
        {"clientes.atualizado_em", "DATETIME"},
        {"dfe_info.id", "INTEGER"},
        {"dfe_info.ult_nsu", "TEXT"},
        {"dfe_info.data_modificado", "DATETIME"},
        {"dfe_info.identificacao", "TEXT"},
        {"entradas_vendas.id", "INTEGER"},
        {"entradas_vendas.id_venda", "INTEGER"},
        {"entradas_vendas.total", "DECIMAL(10,2)"},
        {"entradas_vendas.data_hora", "DATETIME"},
        {"entradas_vendas.forma_pagamento", "VARCHAR(20)"},
        {"entradas_vendas.valor_recebido", "DECIMAL(10,2)"},
        {"entradas_vendas.troco", "DECIMAL(10,2)"},
        {"entradas_vendas.taxa", "REAL"},
        {"entradas_vendas.valor_final", "DECIMAL(10,2)"},
        {"entradas_vendas.desconto", "DECIMAL(10,2)"},
        {"entradas_vendas.adicionado_em", "DATETIME"},
        {"entradas_vendas.atualizado_em", "DATETIME"},
        {"eventos_fiscais.id", "INTEGER"},
        {"eventos_fiscais.tipo_evento", "TEXT"},
        {"eventos_fiscais.id_lote", "INTEGER"},
        {"eventos_fiscais.cstat", "TEXT"},
        {"eventos_fiscais.justificativa", "TEXT"},
        {"eventos_fiscais.codigo", "TEXT"},
        {"eventos_fiscais.xml_path", "TEXT"},
        {"eventos_fiscais.nprot", "TEXT"},
        {"eventos_fiscais.id_nf", "INTEGER"},
        {"eventos_fiscais.atualizado_em", "DATETIME"},
        {"eventos_fiscais.adicionado_em", "DATETIME"},
        {"notas_fiscais.id", "INTEGER"},
        {"notas_fiscais.cstat", "TEXT"},
        {"notas_fiscais.nnf", "INTEGER"},
        {"notas_fiscais.serie", "TEXT"},
        {"notas_fiscais.modelo", "TEXT"},
        {"notas_fiscais.tp_amb", "INTEGER"},
        {"notas_fiscais.xml_path", "TEXT"},
        {"notas_fiscais.valor_total", "DECIMAL(10,2)"},
        {"notas_fiscais.atualizado_em", "DATETIME"},
        {"notas_fiscais.id_venda", "INTEGER"},
        {"notas_fiscais.cnpjemit", "TEXT"},
        {"notas_fiscais.chnfe", "TEXT"},
        {"notas_fiscais.nprot", "TEXT"},
        {"notas_fiscais.cuf", "TEXT"},
        {"notas_fiscais.finalidade", "TEXT"},
        {"notas_fiscais.saida", "BOOL"},
        {"notas_fiscais.id_nf_ref", "INTEGER"},
        {"notas_fiscais.dhemi", "TEXT"},
        {"notas_fiscais.id_emissorcliente", "INTEGER"},
        {"notas_fiscais.adicionado_em", "DATETIME"},
        {"produtos_nota.id", "INTEGER"},
        {"produtos_nota.quantidade", "REAL"},
        {"produtos_nota.descricao", "TEXT"},
        {"produtos_nota.preco", "DECIMAL(10,2)"},
        {"produtos_nota.codigo_barras", "TEXT"},
        {"produtos_nota.un_comercial", "TEXT"},
        {"produtos_nota.ncm", "TEXT"},
        {"produtos_nota.csosn", "TEXT"},
        {"produtos_nota.pis", "TEXT"},
        {"produtos_nota.cfop", "TEXT"},
        {"produtos_nota.aliquota_imposto", "REAL"},
        {"produtos_nota.nitem", "INTEGER"},
        {"produtos_nota.id_nf", "INTEGER"},
        {"produtos_nota.status", "TEXT"},
        {"produtos_nota.cst_icms", "TEXT"},
        {"produtos_nota.tem_st", "BOOLEAN"},
        {"produtos_nota.id_nfdevol", "INTEGER"},
        {"produtos_nota.adicionado", "BOOLEAN"},
        {"produtos_nota.adicionado_em", "DATETIME"},
        {"produtos_nota.atualizado_em", "DATETIME"},
        {"produtos.id", "INTEGER"},
        {"produtos.quantidade", "REAL"},
        {"produtos.descricao", "TEXT"},
        {"produtos.preco", "DECIMAL(10,2)"},
        {"produtos.codigo_barras", "VARCHAR(20)"},
        {"produtos.nf", "INTEGER"},
        {"produtos.un_comercial", "TEXT"},
        {"produtos.preco_fornecedor", "DECIMAL(10,2)"},
        {"produtos.porcent_lucro", "REAL"},
        {"produtos.ncm", "VARCHAR(8)"},
        {"produtos.cest", "TEXT"},
        {"produtos.aliquota_imposto", "REAL"},
        {"produtos.csosn", "VARCHAR(5)"},
        {"produtos.pis", "VARCHAR(5)"},
        {"produtos.local", "TEXT"},
        {"produtos.adicionado_em", "DATETIME"},
        {"produtos.atualizado_em", "DATETIME"},
        {"produtos_vendidos.id", "INTEGER"},
        {"produtos_vendidos.id_produto", "INTEGER"},
        {"produtos_vendidos.id_venda", "INTEGER"},
        {"produtos_vendidos.quantidade", "REAL"},
        {"produtos_vendidos.preco_vendido", "DECIMAL(10,2)"},
        {"produtos_vendidos.adicionado_em", "DATETIME"},
        {"produtos_vendidos.atualizado_em", "DATETIME"},
        {"produtos_vendidos.emitido_nf", "INTEGER"},
        {"rascunho_venda.id", "INTEGER"},
        {"rascunho_venda.id_cliente", "INTEGER"},
        {"rascunho_venda.cpf_manual", "TEXT"},
        {"rascunho_venda.data_hora", "DATETIME"},
        {"rascunho_venda.produtos_json", "TEXT"},
        {"rascunho_venda.forma_pagamento", "TEXT"},
        {"rascunho_venda.desconto", "DECIMAL(10,2)"},
        {"rascunho_venda.taxa", "REAL"},
        {"rascunho_venda.recebido", "DECIMAL(10,2)"},
        {"rascunho_venda.desconto_porcentagem", "REAL"},
        {"rascunho_venda.modelo_nf", "INTEGER"},
        {"rascunho_venda.emitir_todos", "INTEGER"},
        {"rascunho_venda.atualizado_em", "DATETIME"},
        {"vendas2.id", "INTEGER"},
        {"vendas2.cliente", "TEXT"},
        {"vendas2.data_hora", "DATETIME"},
        {"vendas2.total", "DECIMAL(10,2)"},
        {"vendas2.forma_pagamento", "VARCHAR(20)"},
        {"vendas2.valor_recebido", "DECIMAL(10,2)"},
        {"vendas2.troco", "DECIMAL(10,2)"},
        {"vendas2.taxa", "DECIMAL(10,2)"},
        {"vendas2.valor_final", "DECIMAL(10,2)"},
        {"vendas2.desconto", "DECIMAL(10,2)"},
        {"vendas2.esta_pago", "BOOLEAN"},
        {"vendas2.id_cliente", "INTEGER"},
        {"vendas2.adicionado_em", "DATETIME"},
        {"vendas2.atualizado_em", "DATETIME"},
    };
    return tipos.value(tabela + "." + coluna);
}

Conversor::Tipo Conversor::mapearTipo(const QString &tipoSqlite)
{
    const QString t = tipoSqlite.trimmed().toUpper();
    if (t.isEmpty())
        return Tipo::Texto;
    if (t.contains("BOOL"))
        return Tipo::Booleano;
    if (t.contains("DATETIME") || t.contains("TIMESTAMP"))
        return Tipo::DataHora;
    if (t.startsWith("DATE"))
        return Tipo::Data;
    if (t.contains("INT"))
        return Tipo::Inteiro;
    if (t.contains("CHAR") || t.contains("CLOB") || t.contains("TEXT"))
        return Tipo::Texto;
    if (t.contains("BLOB"))
        return Tipo::Binario;
    if (t.contains("REAL") || t.contains("FLOA") || t.contains("DOUB"))
        return Tipo::Real;
    if (t.contains("DEC") || t.contains("NUMERIC") || t.contains("MONEY"))
        return Tipo::Numerico;
    return Tipo::Texto;
}

// Tipos iguais aos que o pgloader gera a partir do SQLite.
QString Conversor::nomeTipoPg(const Coluna &c) const
{
    switch (c.tipo) {
    case Tipo::Inteiro:  return c.serial ? "BIGSERIAL" : "BIGINT";
    case Tipo::Real:     return "REAL";
    case Tipo::Numerico:
        if (c.precisao > 0)
            return QString("NUMERIC(%1,%2)").arg(c.precisao).arg(qMax(c.escala, 0));
        return "NUMERIC";
    case Tipo::Booleano: return "BOOLEAN";
    case Tipo::Data:     return "DATE";
    case Tipo::DataHora: return "TIMESTAMP WITH TIME ZONE";
    case Tipo::Binario:  return "BYTEA";
    case Tipo::Texto:    break;
    }
    return "TEXT";
}

QString Conversor::converterDefault(const QString &dfltBruto, const Coluna &c, const QString &tabela)
{
    QString d = dfltBruto.trimmed();
    // remove parênteses externos: DEFAULT (0)
    while (d.startsWith('(') && d.endsWith(')'))
        d = d.mid(1, d.size() - 2).trimmed();

    if (d.isEmpty() || d.compare("NULL", Qt::CaseInsensitive) == 0)
        return {};

    const QString up = d.toUpper();
    if (up == "CURRENT_TIMESTAMP" || up.startsWith("DATETIME(") || up.startsWith("STRFTIME("))
        return c.tipo == Tipo::Data ? "CURRENT_DATE" : "CURRENT_TIMESTAMP";
    if (up == "CURRENT_DATE" || up.startsWith("DATE("))
        return "CURRENT_DATE";
    if (up == "CURRENT_TIME")
        return "CURRENT_TIME";

    // tira aspas de literais de texto
    QString valor = d;
    bool eraTexto = false;
    if (valor.size() >= 2 && valor.startsWith('\'') && valor.endsWith('\'')) {
        valor = valor.mid(1, valor.size() - 2).replace("''", "'");
        eraTexto = true;
    }

    switch (c.tipo) {
    case Tipo::Booleano: {
        const QString v = valor.toLower();
        if (v == "1" || v == "true" || v == "t") return "true";
        if (v == "0" || v == "false" || v == "f") return "false";
        break;
    }
    case Tipo::Inteiro:
    case Tipo::Real:
    case Tipo::Numerico: {
        const QString n = normalizarNumero(valor);
        if (!n.isEmpty()) return literal(n); // '0' igual ao pgloader ('0'::bigint)
        break;
    }
    case Tipo::Data: {
        QDate dt = parseData(valor);
        if (dt.isValid()) return literal(dt.toString("yyyy-MM-dd"));
        break;
    }
    case Tipo::DataHora: {
        QDateTime dt = parseDataHora(valor);
        if (dt.isValid()) return literal(formatarDataHora(dt));
        break;
    }
    case Tipo::Texto:
        return literal(valor);
    case Tipo::Binario:
        break;
    }

    if (!(eraTexto && valor.isEmpty()))
        emit log(QString("  Aviso: DEFAULT %1 da coluna %2.%3 não foi convertido e será ignorado.")
                     .arg(dfltBruto, tabela, c.nome));
    return {};
}

void Conversor::lerSchemaSqlite(QSqlDatabase &src)
{
    QSqlQuery q(src);
    if (q.exec("PRAGMA user_version") && q.next())
        m_userVersion = q.value(0).toInt();

    if (!q.exec("SELECT name FROM sqlite_master WHERE type = 'table' "
                "AND name NOT LIKE 'sqlite_%' ORDER BY rowid"))
        throw ErroConversao{"Erro lendo sqlite_master: " + q.lastError().text()};

    QStringList nomes;
    while (q.next())
        nomes << q.value(0).toString();

    if (nomes.isEmpty())
        throw ErroConversao{"O banco SQLite não possui tabelas."};

    QSet<QString> nomesPg;
    for (const QString &nome : std::as_const(nomes)) {
        Tabela t;
        t.nomeOrigem = nome;
        t.nome = nome.toLower();
        if (nomesPg.contains(t.nome))
            throw ErroConversao{"Duas tabelas com o mesmo nome (ignorando maiúsculas): " + nome};
        nomesPg.insert(t.nome);

        // colunas
        QSqlQuery qc(src);
        if (!qc.exec(QString("PRAGMA table_info(%1)").arg(ident(nome))))
            throw ErroConversao{"Erro lendo colunas de " + nome + ": " + qc.lastError().text()};
        QList<QPair<int, QString>> pkOrdem;
        QList<QString> dfltBrutos;
        while (qc.next()) {
            Coluna c;
            c.nomeOrigem = qc.value("name").toString();
            c.nome = c.nomeOrigem.toLower();
            c.tipoOrigem = qc.value("type").toString();
            const QString canonico = tipoCanonicoQEstoque(t.nome, c.nome);
            if (!canonico.isEmpty()) {
                const QString declarado = c.tipoOrigem.toUpper().remove(' ');
                if (mapearTipo(declarado) != mapearTipo(canonico) ||
                    (mapearTipo(canonico) == Tipo::Numerico && declarado != canonico)) {
                    emit log(QString("  Coluna %1.%2: no SQLite é '%3', usando '%4' (schema atual do QEstoqueLoja).")
                                 .arg(t.nome, c.nome, c.tipoOrigem.isEmpty() ? "(sem tipo)" : c.tipoOrigem, canonico));
                    c.tipoOrigem = canonico;
                }
            }
            c.tipo = mapearTipo(c.tipoOrigem);
            // o pgloader não mantém os NOT NULL do SQLite (só a chave primária)
            c.notNull = false;
            if (c.tipo == Tipo::Numerico) {
                static const QRegularExpression reTam(R"(\(\s*(\d+)\s*(?:,\s*(\d+)\s*)?\))");
                const auto m = reTam.match(c.tipoOrigem);
                if (m.hasMatch()) {
                    c.precisao = m.captured(1).toInt();
                    c.escala = m.captured(2).isEmpty() ? 0 : m.captured(2).toInt();
                    if (c.precisao <= 0 || c.precisao > 1000 || c.escala > c.precisao)
                        c.precisao = c.escala = -1;
                }
            }
            dfltBrutos << (qc.value("dflt_value").isNull() ? QString() : qc.value("dflt_value").toString());
            const int pk = qc.value("pk").toInt();
            if (pk > 0)
                pkOrdem.append({pk, c.nome});
            t.colunas << c;
        }
        std::sort(pkOrdem.begin(), pkOrdem.end());
        for (const auto &p : pkOrdem)
            t.pk << p.second;

        // Como o pgloader: só "INTEGER PRIMARY KEY AUTOINCREMENT" vira BIGSERIAL.
        bool autoIncremento = false;
        {
            QSqlQuery qs(src);
            qs.prepare("SELECT sql FROM sqlite_master WHERE type = 'table' AND name = ?");
            qs.addBindValue(nome);
            if (qs.exec() && qs.next())
                autoIncremento = qs.value(0).toString().contains("AUTOINCREMENT", Qt::CaseInsensitive);
        }
        if (t.pk.size() == 1) {
            for (Coluna &c : t.colunas)
                if (c.nome == t.pk.first() && c.tipo == Tipo::Inteiro) {
                    c.chaveInteira = true;
                    c.serial = autoIncremento;
                }
        }
        // SQLite deixa gravar decimais em colunas INTEGER (ex.: quantidade = 1.5).
        // Nesse caso cria a coluna como REAL para não perder dados.
        for (Coluna &c : t.colunas) {
            if (c.tipo != Tipo::Inteiro || c.chaveInteira)
                continue;
            const QString col = ident(c.nomeOrigem);
            const QString num = QString("CAST(REPLACE(%1, ',', '.') AS REAL)").arg(col);
            QSqlQuery qd(src);
            const QString sql = QString("SELECT COUNT(*) FROM %1 WHERE "
                                        "(typeof(%2) = 'real' AND %2 <> CAST(%2 AS INTEGER)) OR "
                                        "(typeof(%2) = 'text' AND TRIM(%2) <> '' AND %3 <> CAST(%3 AS INTEGER))")
                                    .arg(ident(nome), col, num);
            if (qd.exec(sql) && qd.next() && qd.value(0).toLongLong() > 0) {
                c.tipo = Tipo::Real;
                emit log(QString("  Coluna %1.%2 é INTEGER mas tem %3 valores decimais: será criada como REAL.")
                             .arg(t.nome, c.nome).arg(qd.value(0).toLongLong()));
            }
        }

        for (int i = 0; i < t.colunas.size(); ++i) {
            Coluna &c = t.colunas[i];
            if (!c.serial && !dfltBrutos[i].isEmpty())
                c.defaultPg = converterDefault(dfltBrutos[i], c, t.nome);
        }

        // chaves estrangeiras
        QSqlQuery qf(src);
        if (qf.exec(QString("PRAGMA foreign_key_list(%1)").arg(ident(nome)))) {
            QMap<int, ChaveEstrangeira> porId;
            while (qf.next()) {
                const int id = qf.value("id").toInt();
                ChaveEstrangeira &fk = porId[id];
                fk.tabelaRef = qf.value("table").toString().toLower();
                fk.de << qf.value("from").toString().toLower();
                const QString para = qf.value("to").toString();
                if (!para.isEmpty())
                    fk.para << para.toLower();
                fk.onDelete = qf.value("on_delete").toString().toUpper();
                fk.onUpdate = qf.value("on_update").toString().toUpper();
            }
            for (auto &fk : porId) {
                if (!fk.para.isEmpty() && fk.para.size() != fk.de.size())
                    fk.para.clear();
                t.fks << fk;
            }
        }

        // índices
        QSqlQuery qi(src);
        if (qi.exec(QString("PRAGMA index_list(%1)").arg(ident(nome)))) {
            while (qi.next()) {
                const QString origem = qi.value("origin").toString();
                if (origem == "pk")
                    continue;
                Indice idx;
                idx.nome = qi.value("name").toString();
                idx.unico = qi.value("unique").toInt() != 0;
                idx.ehConstraintUnique = (origem == "u");
                const bool parcial = qi.value("partial").toInt() != 0;

                QSqlQuery qii(src);
                bool temExpressao = false;
                if (qii.exec(QString("PRAGMA index_info(%1)").arg(ident(idx.nome)))) {
                    while (qii.next()) {
                        if (qii.value("cid").toInt() < 0 || qii.value("name").isNull())
                            temExpressao = true;
                        else
                            idx.colunas << qii.value("name").toString().toLower();
                    }
                }
                if (parcial || temExpressao || idx.colunas.isEmpty()) {
                    emit log(QString("  Aviso: índice %1 de %2 (parcial/expressão) não será recriado.")
                                 .arg(idx.nome, nome));
                    continue;
                }
                if (idx.unico && idx.colunas == t.pk)
                    continue; // já coberto pela chave primária
                t.indices << idx;
            }
        }

        QSqlQuery qn(src);
        if (qn.exec(QString("SELECT COUNT(*) FROM %1").arg(ident(nome))) && qn.next())
            t.linhas = qn.value(0).toLongLong();
        m_totalLinhas += t.linhas;

        m_tabelas << t;
    }
}

// ---------------------------------------------------------------------------
// PostgreSQL

void Conversor::prepararUsuarioEBanco()
{
    emit log(QString("Conectando como administrador (%1) para preparar usuário e database...")
                 .arg(m_p.adminUsuario));

    {
        ConexaoTemporaria adm("QPSQL");
        abrirPg(adm.db(), m_p.host, m_p.porta, "postgres", m_p.adminUsuario, m_p.adminSenha);

        QSqlQuery q(adm.db());
        q.prepare("SELECT 1 FROM pg_roles WHERE rolname = ?");
        q.addBindValue(m_p.usuario);
        if (!q.exec())
            throw ErroConversao{"Erro consultando usuários: " + q.lastError().text()};
        if (q.next()) {
            emit log("Usuário " + m_p.usuario + " já existe (a senha dele não foi alterada).");
        } else {
            emit log("Criando usuário " + m_p.usuario + "...");
            exec(adm.db(), QString("CREATE USER %1 WITH PASSWORD %2")
                               .arg(ident(m_p.usuario), literal(m_p.senha)));
        }

        QSqlQuery qd(adm.db());
        qd.prepare("SELECT 1 FROM pg_database WHERE datname = ?");
        qd.addBindValue(m_p.database);
        if (!qd.exec())
            throw ErroConversao{"Erro consultando databases: " + qd.lastError().text()};
        if (qd.next()) {
            emit log("Database " + m_p.database + " já existe, ajustando dono...");
            exec(adm.db(), QString("ALTER DATABASE %1 OWNER TO %2")
                               .arg(ident(m_p.database), ident(m_p.usuario)));
        } else {
            emit log("Criando database " + m_p.database + "...");
            QSqlQuery qc(adm.db());
            const QString base = QString("CREATE DATABASE %1 OWNER %2")
                                     .arg(ident(m_p.database), ident(m_p.usuario));
            if (!qc.exec(base + " ENCODING 'UTF8' TEMPLATE template0")) {
                emit log("  Não foi possível criar com ENCODING UTF8 (" + qc.lastError().text().trimmed()
                         + "), tentando com o padrão do servidor...");
                exec(adm.db(), base);
            }
        }
    }

    {
        ConexaoTemporaria adm("QPSQL");
        abrirPg(adm.db(), m_p.host, m_p.porta, m_p.database, m_p.adminUsuario, m_p.adminSenha);
        emit log("Ajustando permissões do schema public...");
        exec(adm.db(), "GRANT ALL ON SCHEMA public TO " + ident(m_p.usuario));
        exec(adm.db(), "ALTER SCHEMA public OWNER TO " + ident(m_p.usuario));
    }
}

void Conversor::verificarTabelasExistentes(QSqlDatabase &dst)
{
    QSqlQuery q(dst);
    if (!q.exec("SELECT tablename FROM pg_tables WHERE schemaname = 'public'"))
        throw ErroConversao{"Erro listando tabelas do destino: " + q.lastError().text()};
    QSet<QString> existentes;
    while (q.next())
        existentes.insert(q.value(0).toString());

    QStringList conflitos;
    for (const Tabela &t : std::as_const(m_tabelas))
        if (existentes.contains(t.nome))
            conflitos << t.nome;
    if (existentes.contains("schema_version"))
        conflitos << "schema_version";

    if (conflitos.isEmpty())
        return;

    if (!m_p.substituirTabelas)
        throw ErroConversao{"A database de destino já possui as tabelas: " + conflitos.join(", ")
                            + ".\nMarque \"Substituir tabelas existentes\" para apagá-las e importar "
                              "de novo, ou use outra database."};

    emit log("As seguintes tabelas existentes serão APAGADAS e recriadas: " + conflitos.join(", "));
}

void Conversor::criarTabela(QSqlDatabase &dst, const Tabela &t)
{
    QStringList defs;
    for (const Coluna &c : t.colunas) {
        QString d = ident(c.nome) + ' ' + nomeTipoPg(c);
        if (c.notNull && !c.serial)
            d += " NOT NULL";
        if (!c.defaultPg.isEmpty())
            d += " DEFAULT " + c.defaultPg;
        defs << d;
    }
    if (!t.pk.isEmpty()) {
        QStringList cols;
        for (const QString &c : t.pk)
            cols << ident(c);
        defs << "PRIMARY KEY (" + cols.join(", ") + ")";
    }

    const QString sql = "CREATE TABLE " + ident(t.nome) + " (\n    " + defs.join(",\n    ") + "\n)";
    emit log("Criando tabela " + t.nome + "...");
    exec(dst, sql);
}

void Conversor::avisoValor(const QString &tabela, const Coluna &c, const QVariant &v, const QString &motivo)
{
    const QString chave = tabela + "." + c.nome;
    const int n = ++m_contagemAvisos[chave];
    ++m_totalAvisos;
    if (n <= MAX_EXEMPLOS_AVISO)
        emit log(QString("  Aviso: %1 = '%2' (%3)").arg(chave, v.toString().left(80), motivo));
    else if (n == MAX_EXEMPLOS_AVISO + 1)
        emit log(QString("  Aviso: %1 - mais valores com problema, omitindo os próximos...").arg(chave));
}

QString Conversor::valorSql(const QVariant &v, const Coluna &c, const QString &tabela)
{
    if (v.isNull())
        return "NULL";

    const bool ehInt = ehInteiroVariant(v);
    const bool ehReal = ehRealVariant(v);
    const QString texto = (ehInt || ehReal || v.typeId() == QMetaType::QByteArray) ? QString() : v.toString();

    switch (c.tipo) {
    case Tipo::Texto:
        if (ehReal)
            return literal(formatarDouble(v.toDouble(), 15));
        if (v.typeId() == QMetaType::QByteArray)
            return literal(QString::fromUtf8(v.toByteArray()));
        return literal(v.toString());

    case Tipo::Binario: {
        const QByteArray b = v.typeId() == QMetaType::QByteArray ? v.toByteArray() : v.toString().toUtf8();
        return "'\\x" + QString::fromLatin1(b.toHex()) + "'::bytea";
    }

    case Tipo::Inteiro: {
        if (ehInt)
            return QString::number(v.toLongLong());
        if (ehReal) {
            const double d = v.toDouble();
            if (!std::isfinite(d)) { avisoValor(tabela, c, v, "número inválido, gravado NULL"); return "NULL"; }
            if (d != std::floor(d)) avisoValor(tabela, c, v, "não inteiro, arredondado");
            return QString::number(qRound64(d));
        }
        if (texto.trimmed().isEmpty())
            return "NULL";
        bool ok = false;
        const qlonglong n = texto.trimmed().toLongLong(&ok);
        if (ok)
            return QString::number(n);
        {   // coluna que era BOOLEAN e virou INTEGER
            const QString b = texto.trimmed().toLower();
            if (b == "true" || b == "t") return "1";
            if (b == "false" || b == "f") return "0";
        }
        const QString norm = normalizarNumero(texto);
        if (!norm.isEmpty()) {
            const double d = norm.toDouble();
            if (d != std::floor(d)) avisoValor(tabela, c, v, "não inteiro, arredondado");
            return QString::number(qRound64(d));
        }
        avisoValor(tabela, c, v, "não é inteiro, gravado NULL");
        return "NULL";
    }

    case Tipo::Real:
    case Tipo::Numerico: {
        QString num;
        if (ehInt) {
            num = QString::number(v.toLongLong());
        } else if (ehReal) {
            const double d = v.toDouble();
            if (!std::isfinite(d)) { avisoValor(tabela, c, v, "número inválido, gravado NULL"); return "NULL"; }
            num = formatarDouble(d, 15);
        } else {
            if (texto.trimmed().isEmpty())
                return "NULL";
            num = normalizarNumero(texto);
            if (num.isEmpty()) {
                avisoValor(tabela, c, v, "não é número, gravado NULL");
                return "NULL";
            }
        }
        // NUMERIC(10,2) só aceita valores < 10^(10-2); acima disso o PostgreSQL dá erro
        // (o pgloader descartaria a linha inteira). Aqui só o valor vira NULL.
        if (c.tipo == Tipo::Numerico && c.precisao > 0) {
            const double limite = std::pow(10.0, c.precisao - c.escala);
            const double d = num.toDouble();
            if (std::fabs(std::round(d * std::pow(10.0, c.escala)) / std::pow(10.0, c.escala)) >= limite) {
                avisoValor(tabela, c, v, QString("não cabe em NUMERIC(%1,%2), gravado NULL")
                                             .arg(c.precisao).arg(c.escala));
                return "NULL";
            }
        }
        return num;
    }

    case Tipo::Booleano: {
        // BOOLEAN igual ao pgloader: 0/1 do SQLite -> false/true
        const QString V = "true";
        const QString F = "false";
        const QString vazio = "NULL";
        if (ehInt || ehReal)
            return v.toDouble() != 0.0 ? V : F;
        const QString s = texto.trimmed().toLower();
        if (s.isEmpty())
            return vazio;
        static const QSet<QString> verdadeiro = {"1", "true", "t", "s", "sim", "y", "yes"};
        static const QSet<QString> falso = {"0", "false", "f", "n", "nao", "não", "no"};
        if (verdadeiro.contains(s)) return V;
        if (falso.contains(s)) return F;
        const QString norm = normalizarNumero(s);
        if (!norm.isEmpty())
            return norm.toDouble() != 0.0 ? V : F;
        avisoValor(tabela, c, v, "não é booleano, gravado " + vazio);
        return vazio;
    }

    case Tipo::Data: {
        if (ehInt || ehReal) {
            const QDateTime dt = dataHoraDeNumero(v.toDouble());
            return literal(dt.date().toString("yyyy-MM-dd"));
        }
        const QString s = texto.trimmed();
        if (s.isEmpty() || s == "//" || s == "--" || s == "/  /")
            return "NULL";
        const QDate d = parseData(s);
        if (d.isValid())
            return literal(d.toString("yyyy-MM-dd"));
        avisoValor(tabela, c, v, "data inválida, gravado NULL");
        return "NULL";
    }

    case Tipo::DataHora: {
        if (ehInt || ehReal)
            return literal(formatarDataHora(dataHoraDeNumero(v.toDouble())));
        const QString s = texto.trimmed();
        if (s.isEmpty())
            return "NULL";
        const QDateTime dt = parseDataHora(s);
        if (dt.isValid())
            return literal(formatarDataHora(dt));
        avisoValor(tabela, c, v, "data/hora inválida, gravado NULL");
        return "NULL";
    }
    }
    return "NULL";
}

void Conversor::copiarDados(QSqlDatabase &src, QSqlDatabase &dst, const Tabela &t)
{
    emit log(QString("Copiando %1 (%2 linhas)...").arg(t.nome).arg(t.linhas));
    if (t.linhas == 0)
        return;

    QStringList colsOrigem, colsDestino;
    for (const Coluna &c : t.colunas) {
        colsOrigem << ident(c.nomeOrigem);
        colsDestino << ident(c.nome);
    }

    QSqlQuery q(src);
    q.setForwardOnly(true);
    if (!q.exec("SELECT " + colsOrigem.join(", ") + " FROM " + ident(t.nomeOrigem)))
        throw ErroConversao{"Erro lendo " + t.nomeOrigem + ": " + q.lastError().text()};

    const QString prefixo = "INSERT INTO " + ident(t.nome) + " (" + colsDestino.join(", ") + ") VALUES\n";
    QStringList linhas;
    linhas.reserve(LINHAS_POR_INSERT);

    auto enviar = [&]() {
        if (linhas.isEmpty())
            return;
        exec(dst, prefixo + linhas.join(",\n"));
        m_linhasCopiadas += linhas.size();
        linhas.clear();
        if (m_totalLinhas > 0)
            emit progresso(int(m_linhasCopiadas * 1000 / m_totalLinhas), 1000);
        verificarCancelamento();
    };

    // Chave "id INT PRIMARY KEY" (sem ser rowid) aceita NULL no SQLite. Essas linhas
    // recebem ids novos, depois do maior id existente.
    int idxSerial = -1;
    qlonglong proximoId = 0;
    for (int i = 0; i < t.colunas.size(); ++i) {
        if (t.colunas[i].chaveInteira) {
            idxSerial = i;
            QSqlQuery qm(src);
            if (qm.exec(QString("SELECT MAX(%1) FROM %2").arg(ident(t.colunas[i].nomeOrigem), ident(t.nomeOrigem)))
                && qm.next())
                proximoId = qm.value(0).toLongLong();
        }
    }
    int idsGerados = 0;

    const int n = t.colunas.size();
    QStringList valores;
    while (q.next()) {
        valores.clear();
        for (int i = 0; i < n; ++i) {
            QVariant v = q.value(i);
            if (i == idxSerial && v.isNull()) {
                v = ++proximoId;
                ++idsGerados;
            }
            valores << valorSql(v, t.colunas[i], t.nome);
        }
        linhas << "(" + valores.join(", ") + ")";
        if (linhas.size() >= LINHAS_POR_INSERT)
            enviar();
    }
    if (q.lastError().isValid())
        throw ErroConversao{"Erro lendo " + t.nomeOrigem + ": " + q.lastError().text()};
    enviar();

    if (idsGerados > 0)
        emit log(QString("  Aviso: %1 linhas de %2 estavam com %3 NULL; receberam ids novos.")
                     .arg(idsGerados).arg(t.nome, t.colunas[idxSerial].nome));
}

void Conversor::criarIndices(QSqlDatabase &dst, const Tabela &t)
{
    for (const Indice &idx : t.indices) {
        QStringList cols;
        for (const QString &c : idx.colunas)
            cols << ident(c);
        if (idx.ehConstraintUnique) {
            const QString nome = t.nome + "_" + idx.colunas.join("_") + "_key";
            exec(dst, QString("ALTER TABLE %1 ADD CONSTRAINT %2 UNIQUE (%3)")
                          .arg(ident(t.nome), ident(nome.left(63)), cols.join(", ")));
        } else {
            exec(dst, QString("CREATE %1INDEX %2 ON %3 (%4)")
                          .arg(idx.unico ? "UNIQUE " : "", ident(idx.nome.toLower()),
                               ident(t.nome), cols.join(", ")));
        }
    }
}

void Conversor::ajustarSequencias(QSqlDatabase &dst, const Tabela &t)
{
    for (const Coluna &c : t.colunas) {
        if (!c.serial)
            continue;
        // próximo valor = MAX(id) + 1 (ou 1 se a tabela estiver vazia)
        exec(dst, QString("SELECT setval(pg_get_serial_sequence(%1, %2), "
                          "COALESCE((SELECT MAX(%3) FROM %4), 1), "
                          "(SELECT MAX(%3) IS NOT NULL FROM %4))")
                      .arg(literal(ident(t.nome)), literal(c.nome), ident(c.nome), ident(t.nome)));
    }
}

void Conversor::criarChavesEstrangeiras(QSqlDatabase &dst, const Tabela &t)
{
    QSet<QString> tabelas;
    for (const Tabela &x : std::as_const(m_tabelas))
        tabelas.insert(x.nome);

    for (const ChaveEstrangeira &fk : t.fks) {
        // mesmo nome que o PostgreSQL daria automaticamente (tabela_coluna_fkey),
        // que é o nome que a migração 12 do QEstoqueLoja procura.
        const QString nome = (t.nome + "_" + fk.de.join("_") + "_fkey").left(63);

        if (!tabelas.contains(fk.tabelaRef)) {
            emit log(QString("  Aviso: FK %1 ignorada: tabela referenciada '%2' não existe.")
                         .arg(nome, fk.tabelaRef));
            ++m_fksIgnoradas;
            continue;
        }

        QStringList de, para;
        for (const QString &c : fk.de) de << ident(c);
        for (const QString &c : fk.para) para << ident(c);

        QString sql = QString("ALTER TABLE %1 ADD CONSTRAINT %2 FOREIGN KEY (%3) REFERENCES %4")
                          .arg(ident(t.nome), ident(nome), de.join(", "), ident(fk.tabelaRef));
        if (!para.isEmpty())
            sql += " (" + para.join(", ") + ")";
        if (!fk.onDelete.isEmpty() && fk.onDelete != "NO ACTION")
            sql += " ON DELETE " + fk.onDelete;
        if (!fk.onUpdate.isEmpty() && fk.onUpdate != "NO ACTION")
            sql += " ON UPDATE " + fk.onUpdate;

        // SQLite não obriga as FKs, então pode haver dados "órfãos" (ex.: id_cliente = -1).
        // Nesse caso a FK é ignorada (como o pgloader faz) em vez de abortar a conversão.
        exec(dst, "SAVEPOINT sp_fk");
        QSqlQuery q(dst);
        if (q.exec(sql)) {
            exec(dst, "RELEASE SAVEPOINT sp_fk");
        } else {
            const QString erro = q.lastError().databaseText().trimmed();
            exec(dst, "ROLLBACK TO SAVEPOINT sp_fk");
            exec(dst, "RELEASE SAVEPOINT sp_fk");
            ++m_fksIgnoradas;
            emit log(QString("  Aviso: FK %1 não criada (%2)").arg(nome, erro.section('\n', 0, 0)));
        }
    }
}

void Conversor::gravarSchemaVersion(QSqlDatabase &dst, int versao)
{
    emit log(QString("Gravando schema_version = %1...").arg(versao));
    exec(dst, "CREATE TABLE IF NOT EXISTS schema_version (version integer)");
    exec(dst, "DELETE FROM schema_version");
    exec(dst, QString("INSERT INTO schema_version(version) VALUES (%1)").arg(versao));
}

void Conversor::conferirContagens(QSqlDatabase &dst)
{
    emit log("Conferindo quantidade de linhas...");
    bool tudoOk = true;
    for (const Tabela &t : std::as_const(m_tabelas)) {
        QSqlQuery q(dst);
        qint64 n = -1;
        if (q.exec("SELECT COUNT(*) FROM " + ident(t.nome)) && q.next())
            n = q.value(0).toLongLong();
        const bool ok = (n == t.linhas);
        tudoOk = tudoOk && ok;
        emit log(QString("  %1 %2: SQLite %3 / PostgreSQL %4")
                     .arg(ok ? "[OK]  " : "[ERRO]", t.nome).arg(t.linhas).arg(n));
    }
    if (!tudoOk)
        emit log("ATENÇÃO: a quantidade de linhas não bate em alguma tabela!");
}
