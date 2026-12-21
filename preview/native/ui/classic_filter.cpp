#include "classic_filter.hpp"

#include "library_model.hpp"

#include <utility>

namespace biglybtc::ui {

ClassicFilter::ClassicFilter(bool completed, QObject* parent)
    : QSortFilterProxyModel(parent), completed_(completed) {
  setDynamicSortFilter(true);
  setSortRole(Qt::UserRole);
  setFilterRole(LibraryModel::CompletionRole);
  setFilterCaseSensitivity(Qt::CaseInsensitive);
  // Completion changes arrive on the progress columns, name changes on column 0.
  // Every changed column must therefore be relevant to this row predicate.
  setFilterKeyColumn(-1);
}

bool ClassicFilter::lessThan(const QModelIndex& left, const QModelIndex& right) const {
  // Default library name sorts compare the stored strings directly. Going through
  // data() would construct two temporary variants for every comparison.
  if (left.column() == 0 && right.column() == 0 && sortRole() == Qt::UserRole && !isSortLocaleAware()) {
    if (const auto* model = qobject_cast<const LibraryModel*>(left.model())) {
      return model->compareNames(left.row(), right.row(), sortCaseSensitivity()) < 0;
    }
  }
  return QSortFilterProxyModel::lessThan(left, right);
}

void ClassicFilter::setQuery(QString query) {
  if (query_ == query) { return; }
  beginFilterChange();
  query_ = std::move(query);
  endFilterChange(Direction::Rows);
}

void ClassicFilter::setTags(TagStripPresentation data,QSet<QString> selected,bool inclusive){if(tags_==data&&selectedTags_==selected&&inclusive_==inclusive){return;}beginFilterChange();tags_=std::move(data);selectedTags_=std::move(selected);inclusive_=inclusive;tagSelection_.setData(tags_);tagSelection_.setSelected(selectedTags_);tagSelection_.setInclusive(inclusive);endFilterChange(Direction::Rows);}
bool ClassicFilter::filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const {
  const auto* model = sourceModel();
  if (!model || sourceParent.isValid()) { return false; }
  const auto index = model->index(sourceRow, 0, sourceParent);
  if (!index.isValid()) { return false; }
  const auto completion = model->data(index, LibraryModel::CompletionRole);
  return completion.isValid() && completion.toBool() == completed_
      && model->data(index, Qt::DisplayRole).toString().contains(query_, Qt::CaseInsensitive)
      && tagSelection_.accepts(model->data(index,LibraryModel::HashRole).toString(),model->data(index,LibraryModel::CategoryRole).toString());
}

} // namespace biglybtc::ui
