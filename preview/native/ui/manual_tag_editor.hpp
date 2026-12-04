// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../app/manual_tag_commands.hpp"
#include "biglybtc/tag_rate_limits.hpp"
#include <QDialog>
#include <QPointer>
class QToolButton;class QAction;
class QTableWidget;class QLineEdit;class QLabel;class QPushButton;class QCheckBox;class QPlainTextEdit;
namespace biglybtc::ui {
struct ManualTagEditorRow {
  std::optional<qint32> id;
  QString label,name,detail;
  bool editable=false,canAddMember=false,canRemoveMember=false,visible=true;
  std::optional<QString> group;bool groupEditable=false;
  std::optional<std::array<qint32,3>> colour;bool colourEditable=false;
  QString constraintExpression,constraintOptions;
  bool constraintEditable=false,constraintEnabled=true;
  std::size_t members=0;
  quint32 assignmentFlags=0;bool assignmentEditable=false;
  std::optional<core::SavedTagRateLimits> rates;bool ratesEditable=false;
  std::optional<bool> untagged={};bool untaggedEditable=false;
  QStringList trackerNames={};bool trackersEditable=false;
  bool rssEnabled=false,rssEditable=false;
};
struct ManualTagEditorValues {
  std::shared_ptr<const core::SavedDownloadTags> tags;
  std::vector<ManualTagEditorRow> rows;
  bool writable=false;
};
// Fresh bounded projection from owned source bytes; GUI hints confer no worker
// permission. Unknown/localization names and malformed rows remain explicit.
std::optional<ManualTagEditorValues> manualTagEditorValues(ManualTagCommandPresentation);
class ManualTagManagerDialog final:public QDialog {
  Q_OBJECT
public:
  explicit ManualTagManagerDialog(quint64 session,QWidget* parent=nullptr);
  void setPresentation(ManualTagCommandPresentation);
  void setPending(const ManualTagCommand&);
  void setResult(ManualTagCommandPresentation);
  void setAvailable(bool);
  void showFailure(const QString&);
  void invalidateSession();
signals:
  void commandRequested(biglybtc::ui::ManualTagCommand);
private:
  void selectRow();void updateButtons();void assignmentAction(quint32,bool);void setRateLimit(bool,qint32);void customRateLimit(bool);void create();void rename();void remove();void visibility(bool);void saveConstraint();void saveTrackers();void syncTrackers();void saveUntagged(bool reset=false);void saveGroup();void chooseColour();void clearColour();
  void intent(ManualTagCommand);
  const ManualTagEditorRow* selected() const;
  quint64 session_=0,generation_=0,lastRequest_=0;
  bool available_=true,writable_=false,rendering_=false,extendedRates_=false;
  std::optional<ManualTagCommand> pending_;
  std::vector<ManualTagEditorRow> rows_;
  QPointer<QTableWidget> table_;QPointer<QLineEdit> name_;QPointer<QLabel> status_;
  QPointer<QToolButton> assignments_;std::array<QPointer<QAction>,7> assignmentItems_;
  QPointer<QToolButton> speedLimits_;std::array<QPointer<QAction>,2> speedHeaders_,speedDisabled_;
  QPointer<QPushButton> create_,rename_,remove_,reload_;QPointer<QCheckBox> visible_;
  QPointer<QCheckBox> rss_;
  QPointer<QPlainTextEdit> constraintExpression_;QPointer<QLineEdit> constraintOptions_;
  QPointer<QCheckBox> untagged_;QPointer<QPushButton> untaggedSave_,untaggedDefault_;
  QPointer<QLineEdit> trackers_;QPointer<QPushButton> trackersSave_,trackersSync_;
  QPointer<QLineEdit> group_;QPointer<QPushButton> groupSave_;
  QPointer<QLabel> colourLabel_;QPointer<QPushButton> colourChoose_,colourDefault_;
  QPointer<QCheckBox> constraintEnabled_;QPointer<QPushButton> constraintSave_;
};
} // namespace biglybtc::ui
