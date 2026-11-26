#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QWidget>
#include "conversor.h"

class QLineEdit;
class QSpinBox;
class QCheckBox;
class QGroupBox;
class QPushButton;
class QProgressBar;
class QPlainTextEdit;
class QThread;

class MainWindow : public QWidget
{
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    void closeEvent(QCloseEvent *e) override;

private slots:
    void procurarArquivo();
    void testarConexao();
    void converter();
    void cancelar();
    void adicionarLog(const QString &msg);
    void atualizarProgresso(int atual, int total);
    void conversaoTerminou(bool ok, const QString &resumo);

private:
    ParametrosConversao lerParametros() const;
    bool validar(bool exigirArquivo);
    void setRodando(bool rodando);
    void carregarConfig();
    void salvarConfig();

    QLineEdit *m_arquivo;
    QLineEdit *m_host;
    QSpinBox *m_porta;
    QLineEdit *m_usuario;
    QLineEdit *m_senha;
    QLineEdit *m_database;
    QGroupBox *m_grupoAdmin;
    QLineEdit *m_adminUsuario;
    QLineEdit *m_adminSenha;
    QCheckBox *m_substituir;

    QPushButton *m_btnTestar;
    QPushButton *m_btnConverter;
    QPushButton *m_btnCancelar;
    QProgressBar *m_progresso;
    QPlainTextEdit *m_log;

    QThread *m_thread = nullptr;
    Conversor *m_conversor = nullptr;
};

#endif // MAINWINDOW_H
