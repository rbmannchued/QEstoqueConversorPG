#ifndef CONVERSOR_H
#define CONVERSOR_H

#include <QObject>
#include <QString>
#include <QStringList>
#include <QList>
#include <QHash>
#include <QVariant>
#include <atomic>

class QSqlDatabase;

struct ParametrosConversao {
    QString arquivoSqlite;

    QString host = "localhost";
    int porta = 5432;

    QString usuario;
    QString senha;
    QString database;

    bool criarUsuarioEBanco = true;
    QString adminUsuario = "postgres";
    QString adminSenha;

    bool substituirTabelas = false;
};

class Conversor : public QObject
{
    Q_OBJECT
public:
    explicit Conversor(const ParametrosConversao &p, QObject *parent = nullptr);

    // Testa a conexão (como admin, se "criar" estiver marcado; senão como o usuário).
    // Retorna mensagem vazia em caso de sucesso, ou o erro.
    static QString testarConexao(const ParametrosConversao &p, QString *versaoServidor);

public slots:
    void executar();
    void cancelar() { m_cancelado = true; }

signals:
    void log(const QString &msg);
    void progresso(int atual, int total);
    void terminou(bool ok, const QString &resumo);

public:
    enum class Tipo { Inteiro, Real, Numerico, Booleano, Data, DataHora, Texto, Binario };

    struct Coluna {
        QString nome;        // nome no PostgreSQL (minúsculo)
        QString nomeOrigem;  // nome no SQLite
        QString tipoOrigem;
        Tipo tipo = Tipo::Texto;
        bool notNull = false;
        QString defaultPg;   // vazio = sem default
        bool serial = false;      // BIGSERIAL (só quando o SQLite usa AUTOINCREMENT, como o pgloader)
        bool chaveInteira = false; // única coluna da PK e inteira
        int precisao = -1;        // DECIMAL(p,s)
        int escala = -1;
    };

    struct ChaveEstrangeira {
        QStringList de;
        QString tabelaRef;
        QStringList para;    // pode ficar vazio (= chave primária da tabela referenciada)
        QString onDelete;
        QString onUpdate;
    };

    struct Indice {
        QString nome;
        bool unico = false;
        bool ehConstraintUnique = false; // veio de UNIQUE na definição da tabela
        QStringList colunas;
    };

    struct Tabela {
        QString nome;
        QString nomeOrigem;
        QList<Coluna> colunas;
        QStringList pk;
        QList<ChaveEstrangeira> fks;
        QList<Indice> indices;
        qint64 linhas = 0;
    };

private:
    void lerSchemaSqlite(QSqlDatabase &src);
    void prepararUsuarioEBanco();
    void verificarTabelasExistentes(QSqlDatabase &dst);
    void criarTabela(QSqlDatabase &dst, const Tabela &t);
    void copiarDados(QSqlDatabase &src, QSqlDatabase &dst, const Tabela &t);
    void criarIndices(QSqlDatabase &dst, const Tabela &t);
    void ajustarSequencias(QSqlDatabase &dst, const Tabela &t);
    void criarChavesEstrangeiras(QSqlDatabase &dst, const Tabela &t);
    void gravarSchemaVersion(QSqlDatabase &dst, int versao);
    void conferirContagens(QSqlDatabase &dst);

    QString valorSql(const QVariant &v, const Coluna &c, const QString &tabela);
    void avisoValor(const QString &tabela, const Coluna &c, const QVariant &v, const QString &motivo);
    void exec(QSqlDatabase &db, const QString &sql);
    void verificarCancelamento();

    static Tipo mapearTipo(const QString &tipoSqlite);
    QString nomeTipoPg(const Coluna &c) const;
    QString converterDefault(const QString &dflt, const Coluna &c, const QString &tabela);

    ParametrosConversao m_p;
    std::atomic<bool> m_cancelado{false};
    QList<Tabela> m_tabelas;
    qint64 m_totalLinhas = 0;
    qint64 m_linhasCopiadas = 0;
    int m_userVersion = 0;
    QHash<QString, int> m_contagemAvisos; // "tabela.coluna" -> quantidade
    int m_totalAvisos = 0;
    int m_fksIgnoradas = 0;
};

#endif // CONVERSOR_H
