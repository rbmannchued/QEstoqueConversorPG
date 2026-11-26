#include "mainwindow.h"

#include <QLineEdit>
#include <QSpinBox>
#include <QCheckBox>
#include <QGroupBox>
#include <QPushButton>
#include <QProgressBar>
#include <QPlainTextEdit>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QLabel>
#include <QFileDialog>
#include <QMessageBox>
#include <QThread>
#include <QSettings>
#include <QCloseEvent>
#include <QFontDatabase>
#include <QDateTime>
#include <QStandardPaths>
#include <QApplication>
#include <QSqlDatabase>

MainWindow::MainWindow(QWidget *parent)
    : QWidget(parent)
{
    setWindowTitle("QEstoqueLoja - Conversor SQLite → PostgreSQL");
    resize(720, 720);

    // --- origem ---
    auto *grupoOrigem = new QGroupBox("Banco SQLite de origem (estoque.db)");
    m_arquivo = new QLineEdit;
    m_arquivo->setPlaceholderText("Caminho do arquivo estoque.db");
    auto *btnProcurar = new QPushButton("Procurar...");
    connect(btnProcurar, &QPushButton::clicked, this, &MainWindow::procurarArquivo);
    auto *layOrigem = new QHBoxLayout(grupoOrigem);
    layOrigem->addWidget(m_arquivo);
    layOrigem->addWidget(btnProcurar);

    // --- servidor / destino ---
    auto *grupoDestino = new QGroupBox("PostgreSQL de destino");
    m_host = new QLineEdit("localhost");
    m_porta = new QSpinBox;
    m_porta->setRange(1, 65535);
    m_porta->setValue(5432);
    m_usuario = new QLineEdit;
    m_usuario->setPlaceholderText("ex.: qestoque");
    m_senha = new QLineEdit;
    m_senha->setEchoMode(QLineEdit::Password);
    m_database = new QLineEdit;
    m_database->setPlaceholderText("ex.: qestoqueloja");
    auto *formDestino = new QFormLayout(grupoDestino);
    formDestino->addRow("Servidor (host/IP):", m_host);
    formDestino->addRow("Porta:", m_porta);
    formDestino->addRow("Usuário do app:", m_usuario);
    formDestino->addRow("Senha do usuário:", m_senha);
    formDestino->addRow("Nome da database:", m_database);

    // --- admin ---
    m_grupoAdmin = new QGroupBox("Criar usuário e database automaticamente (usa o administrador do PostgreSQL)");
    m_grupoAdmin->setCheckable(true);
    m_grupoAdmin->setChecked(true);
    m_adminUsuario = new QLineEdit("postgres");
    m_adminSenha = new QLineEdit;
    m_adminSenha->setEchoMode(QLineEdit::Password);
    auto *formAdmin = new QFormLayout(m_grupoAdmin);
    formAdmin->addRow("Usuário administrador:", m_adminUsuario);
    formAdmin->addRow("Senha do administrador:", m_adminSenha);
    auto *dica = new QLabel("Desmarque se o usuário e a database já existirem e o usuário "
                            "tiver permissão para criar tabelas nela.");
    dica->setWordWrap(true);
    dica->setStyleSheet("color: gray;");
    formAdmin->addRow(dica);

    m_substituir = new QCheckBox("Substituir tabelas que já existirem na database de destino (APAGA os dados delas)");

    // --- botões ---
    m_btnTestar = new QPushButton("Testar conexão");
    m_btnConverter = new QPushButton("Converter");
    m_btnConverter->setDefault(true);
    m_btnCancelar = new QPushButton("Cancelar");
    m_btnCancelar->setEnabled(false);
    connect(m_btnTestar, &QPushButton::clicked, this, &MainWindow::testarConexao);
    connect(m_btnConverter, &QPushButton::clicked, this, &MainWindow::converter);
    connect(m_btnCancelar, &QPushButton::clicked, this, &MainWindow::cancelar);
    auto *layBotoes = new QHBoxLayout;
    layBotoes->addWidget(m_btnTestar);
    layBotoes->addStretch();
    layBotoes->addWidget(m_btnCancelar);
    layBotoes->addWidget(m_btnConverter);

    m_progresso = new QProgressBar;
    m_progresso->setRange(0, 1000);
    m_progresso->setValue(0);
    m_progresso->setFormat("%p%");

    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_log->setMaximumBlockCount(20000);

    auto *lay = new QVBoxLayout(this);
    lay->addWidget(grupoOrigem);
    lay->addWidget(grupoDestino);
    lay->addWidget(m_grupoAdmin);
    lay->addWidget(m_substituir);
    lay->addLayout(layBotoes);
    lay->addWidget(m_progresso);
    lay->addWidget(m_log, 1);

    carregarConfig();

    if (!QSqlDatabase::isDriverAvailable("QPSQL"))
        adicionarLog("ATENÇÃO: driver QPSQL não encontrado. Drivers disponíveis: "
                     + QSqlDatabase::drivers().join(", "));
}

MainWindow::~MainWindow()
{
    salvarConfig();
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    if (m_thread) {
        QMessageBox::warning(this, windowTitle(),
                             "A conversão ainda está em andamento. Cancele e aguarde antes de fechar.");
        e->ignore();
        return;
    }
    e->accept();
}

void MainWindow::carregarConfig()
{
    QSettings s;
    m_arquivo->setText(s.value("arquivo").toString());
    m_host->setText(s.value("host", "localhost").toString());
    m_porta->setValue(s.value("porta", 5432).toInt());
    m_usuario->setText(s.value("usuario").toString());
    m_database->setText(s.value("database").toString());
    m_grupoAdmin->setChecked(s.value("criar", true).toBool());
    m_adminUsuario->setText(s.value("adminUsuario", "postgres").toString());
}

void MainWindow::salvarConfig()
{
    // senhas não são salvas
    QSettings s;
    s.setValue("arquivo", m_arquivo->text());
    s.setValue("host", m_host->text());
    s.setValue("porta", m_porta->value());
    s.setValue("usuario", m_usuario->text());
    s.setValue("database", m_database->text());
    s.setValue("criar", m_grupoAdmin->isChecked());
    s.setValue("adminUsuario", m_adminUsuario->text());
}

void MainWindow::procurarArquivo()
{
    QString inicial = m_arquivo->text();
    if (inicial.isEmpty())
        inicial = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    const QString f = QFileDialog::getOpenFileName(this, "Selecione o banco SQLite", inicial,
                                                   "Banco SQLite (*.db *.sqlite *.sqlite3);;Todos os arquivos (*)");
    if (!f.isEmpty())
        m_arquivo->setText(f);
}

ParametrosConversao MainWindow::lerParametros() const
{
    ParametrosConversao p;
    p.arquivoSqlite = m_arquivo->text().trimmed();
    p.host = m_host->text().trimmed();
    p.porta = m_porta->value();
    p.usuario = m_usuario->text().trimmed();
    p.senha = m_senha->text();
    p.database = m_database->text().trimmed();
    p.criarUsuarioEBanco = m_grupoAdmin->isChecked();
    p.adminUsuario = m_adminUsuario->text().trimmed();
    p.adminSenha = m_adminSenha->text();
    p.substituirTabelas = m_substituir->isChecked();
    return p;
}

bool MainWindow::validar(bool exigirArquivo)
{
    const ParametrosConversao p = lerParametros();
    QStringList faltando;
    if (exigirArquivo && p.arquivoSqlite.isEmpty()) faltando << "arquivo SQLite";
    if (p.host.isEmpty()) faltando << "servidor";
    if (p.criarUsuarioEBanco && p.adminUsuario.isEmpty()) faltando << "usuário administrador";
    if (exigirArquivo || !p.criarUsuarioEBanco) {
        if (p.usuario.isEmpty()) faltando << "usuário do app";
        if (p.database.isEmpty()) faltando << "nome da database";
    }
    if (!faltando.isEmpty()) {
        QMessageBox::warning(this, windowTitle(), "Preencha: " + faltando.join(", ") + ".");
        return false;
    }
    if (exigirArquivo && p.senha.isEmpty()) {
        if (QMessageBox::question(this, windowTitle(), "A senha do usuário do app está vazia. Continuar assim?")
            != QMessageBox::Yes)
            return false;
    }
    return true;
}

void MainWindow::testarConexao()
{
    if (!validar(false))
        return;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    QString versao;
    const ParametrosConversao p = lerParametros();
    const QString erro = Conversor::testarConexao(p, &versao);
    QApplication::restoreOverrideCursor();

    if (erro.isEmpty()) {
        adicionarLog("Conexão OK: " + versao);
        QMessageBox::information(this, windowTitle(),
                                 QString("Conexão OK como %1.\n\n%2")
                                     .arg(p.criarUsuarioEBanco ? p.adminUsuario : p.usuario, versao));
    } else {
        adicionarLog("Falha na conexão: " + erro);
        QMessageBox::critical(this, windowTitle(), erro);
    }
}

void MainWindow::converter()
{
    if (m_thread || !validar(true))
        return;

    const ParametrosConversao p = lerParametros();
    if (p.substituirTabelas &&
        QMessageBox::warning(this, windowTitle(),
                             QString("As tabelas que já existirem na database \"%1\" serão APAGADAS "
                                     "e recriadas com os dados do SQLite.\n\nContinuar?").arg(p.database),
                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;

    salvarConfig();
    m_log->clear();
    m_progresso->setValue(0);
    adicionarLog("Iniciando conversão...");

    m_thread = new QThread(this);
    m_conversor = new Conversor(p);
    m_conversor->moveToThread(m_thread);

    connect(m_thread, &QThread::started, m_conversor, &Conversor::executar);
    connect(m_conversor, &Conversor::log, this, &MainWindow::adicionarLog);
    connect(m_conversor, &Conversor::progresso, this, &MainWindow::atualizarProgresso);
    connect(m_conversor, &Conversor::terminou, this, &MainWindow::conversaoTerminou);
    connect(m_conversor, &Conversor::terminou, m_thread, &QThread::quit);
    connect(m_thread, &QThread::finished, m_conversor, &QObject::deleteLater);
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    connect(m_thread, &QThread::finished, this, [this]() {
        m_thread = nullptr;
        m_conversor = nullptr;
        setRodando(false);
    });

    setRodando(true);
    m_thread->start();
}

void MainWindow::cancelar()
{
    if (m_conversor) {
        m_conversor->cancelar(); // flag atômica, seguro chamar de outra thread
        adicionarLog("Cancelando...");
        m_btnCancelar->setEnabled(false);
    }
}

void MainWindow::setRodando(bool rodando)
{
    m_btnConverter->setEnabled(!rodando);
    m_btnTestar->setEnabled(!rodando);
    m_btnCancelar->setEnabled(rodando);
    for (QWidget *w : {static_cast<QWidget *>(m_arquivo), static_cast<QWidget *>(m_host),
                       static_cast<QWidget *>(m_porta), static_cast<QWidget *>(m_usuario),
                       static_cast<QWidget *>(m_senha), static_cast<QWidget *>(m_database),
                       static_cast<QWidget *>(m_grupoAdmin), static_cast<QWidget *>(m_substituir)})
        w->setEnabled(!rodando);
}

void MainWindow::adicionarLog(const QString &msg)
{
    m_log->appendPlainText(QTime::currentTime().toString("HH:mm:ss") + "  " + msg);
}

void MainWindow::atualizarProgresso(int atual, int total)
{
    m_progresso->setMaximum(total);
    m_progresso->setValue(atual);
}

void MainWindow::conversaoTerminou(bool ok, const QString &resumo)
{
    if (ok) {
        QMessageBox::information(this, windowTitle(),
                                 resumo + "\n\nAgora configure o QEstoqueLoja para usar o PostgreSQL "
                                          "(Configurações → Banco de dados) com esses dados.");
    } else {
        QMessageBox::critical(this, windowTitle(), "A conversão falhou:\n\n" + resumo);
    }
}
