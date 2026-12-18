// SPDX-License-Identifier: GPL-2.0-or-later

#include "fqterm.h"
#include "fqterm_path.h"
#include "fqterm_http.h"
#include "fqterm_config.h"
#include "fqterm_filedialog.h"

#include <QFileInfo>
#include <QStringList>
#include <QTextCodec>
#include <QUrl>

namespace FQTerm {

namespace {

// Decode an RFC 5987 / RFC 6266 extended parameter value, e.g.
// UTF-8''2916066627206915312.jpg or UTF-8''%E4%B8%AD%E6%96%87.jpg.
QString decodeExtParamValue(const QString &value) {
  QString v = value.trimmed();
  if (v.size() >= 2 && v.startsWith('"') && v.endsWith('"')) {
    v = v.mid(1, v.size() - 2);
  }

  QString charset = QStringLiteral("UTF-8");
  QString encoded = v;
  int firstQuote = v.indexOf('\'');
  int secondQuote = firstQuote >= 0 ? v.indexOf('\'', firstQuote + 1) : -1;
  if (firstQuote >= 0 && secondQuote > firstQuote) {
    charset = v.left(firstQuote).trimmed();
    encoded = v.mid(secondQuote + 1);
  }

  QByteArray bytes = QByteArray::fromPercentEncoding(encoded.toLatin1());
  QTextCodec *codec = QTextCodec::codecForName(charset.toLatin1());
  if (codec != NULL) {
    return codec->toUnicode(bytes);
  }
  return QString::fromUtf8(bytes);
}

// Decode a regular header parameter value that may contain raw UTF-8 bytes.
QString decodeHeaderValue(const QString &value) {
  QByteArray raw = value.toLatin1();
  QTextCodec::ConverterState state;
  QTextCodec *utf8 = QTextCodec::codecForName("UTF-8");
  if (utf8 != NULL) {
    QString decoded = utf8->toUnicode(raw.constData(), raw.size(), &state);
    if (state.invalidChars == 0) {
      return decoded;
    }
  }
  return QString::fromLatin1(raw);
}

QString sanitizeFileName(const QString &name) {
  QString result = name;
  result.replace('\\', '/');
  int slash = result.lastIndexOf('/');
  if (slash >= 0) {
    result = result.mid(slash + 1);
  }
  QString cleaned;
  for (int i = 0; i < result.size(); ++i) {
    QChar c = result.at(i);
    if (c.unicode() >= 0x20 && c.unicode() != 0x7f) {
      cleaned.append(c);
    }
  }
  cleaned = cleaned.trimmed();
  if (cleaned == "." || cleaned == "..") {
    return QString();
  }
  return cleaned;
}

// Extract the filename from a Content-Disposition header. Supports both
// filename="..." (RFC 6266) and filename*=UTF-8''... (RFC 5987).
QString parseContentDispositionFileName(const QByteArray &header) {
  if (header.isEmpty()) {
    return QString();
  }

  // Treat the header as Latin-1 so indices correspond to raw bytes; the
  // actual values are decoded according to their own encoding afterwards.
  QString h = QString::fromLatin1(header);
  QString plainName;
  QString extName;

  int i = 0;
  while (i < h.size()) {
    while (i < h.size() && (h.at(i).isSpace() || h.at(i) == ';')) {
      ++i;
    }
    if (i >= h.size()) {
      break;
    }

    int eq = h.indexOf('=', i);
    if (eq < 0) {
      break;
    }
    int semi = h.indexOf(';', i);
    if (semi >= 0 && semi < eq) {
      i = semi + 1;
      continue;
    }

    QString key = h.mid(i, eq - i).trimmed().toLower();
    i = eq + 1;
    while (i < h.size() && h.at(i).isSpace()) {
      ++i;
    }

    QString value;
    if (i < h.size() && h.at(i) == '"') {
      ++i;
      QString raw;
      while (i < h.size()) {
        QChar c = h.at(i++);
        if (c == '\\' && i < h.size()) {
          raw.append(h.at(i++));
        } else if (c == '"') {
          break;
        } else {
          raw.append(c);
        }
      }
      value = raw;
      while (i < h.size() && h.at(i) != ';') {
        ++i;
      }
    } else {
      int start = i;
      while (i < h.size() && h.at(i) != ';') {
        ++i;
      }
      value = h.mid(start, i - start).trimmed();
    }

    if (key == QLatin1String("filename*")) {
      if (extName.isEmpty()) {
        extName = decodeExtParamValue(value);
      }
    } else if (key == QLatin1String("filename")) {
      if (plainName.isEmpty()) {
        plainName = decodeHeaderValue(value);
      }
    }
  }

  return sanitizeFileName(!extName.isEmpty() ? extName : plainName);
}

// Best-effort filename extraction from the URL. Handles URLs such as
// https://host/att.php?s.9.123.456.jpg where the path itself is generic.
QString fileNameFromUrl(const QUrl &url) {
  QString name = QFileInfo(url.path()).fileName();
  if (!name.isEmpty()) {
    QString suffix = QFileInfo(name).suffix().toLower();
    static const QStringList genericSuffixes = QStringList()
        << "php" << "asp" << "aspx" << "jsp" << "cgi" << "do" << "action"
        << "html" << "htm";
    if (!suffix.isEmpty() && !genericSuffixes.contains(suffix)) {
      return sanitizeFileName(name);
    }
  }

  QString query = url.query(QUrl::FullyDecoded);
  if (!query.isEmpty() && !query.contains('&')) {
    QString candidate = query;
    int eq = candidate.indexOf('=');
    if (eq >= 0) {
      candidate = candidate.mid(eq + 1);
    }
    candidate = candidate.section('/', -1);
    QFileInfo fi(candidate);
    if (!fi.suffix().isEmpty()) {
      return sanitizeFileName(candidate);
    }
  }
  return sanitizeFileName(name);
}

}  // namespace

QMap<QString, int> FQTermHttp::downloadMap_;
QMutex FQTermHttp::mutex_;

FQTermHttp::FQTermHttp(FQTermConfig *config, QWidget *p, const QString &poolDir, int serverEncodingID)
  : nam_(new QNetworkAccessManager), poolDir_(poolDir)  {
  // 	m_pDialog = NULL;
  config_ = config;

  serverEncodingID_ = serverEncodingID;

 }

FQTermHttp::~FQTermHttp() {
}

void FQTermHttp::cancel() {
  if(netreply_){
    netreply_->abort();
  }
  if (QFile::exists(cacheFileName_)) {
    QFile::remove(cacheFileName_);
  }

  emit done(this);
}



void FQTermHttp::getLink(const QString &url, bool preview) {
  QUrl u(url);
  getLink(u,preview);
}

void FQTermHttp::getLink(const QUrl& url, bool preview) {
  QUrl u=url;
  isExisting_ = false;
  isPreview_ = preview;
  previewEmitted = false;
  lastPercent_ = 0;
  if (u.isRelative() || u.scheme() == "file") {
    emit previewImage(cacheFileName_, false, true);
    emit done(this);
    return ;
  }

  if (QFile::exists(getPath(USER_CONFIG) + "hosts.cfg")) {
    config_ = new FQTermConfig(getPath(USER_CONFIG) + "hosts.cfg");
    QString strTmp = config_->getItemValue("hosts", u.host().toLocal8Bit());
    if (!strTmp.isEmpty()) {
      QString strUrl = u.toString();
      strUrl.replace(QRegExp(u.host(), Qt::CaseInsensitive), strTmp);
      u = strUrl;
    }
  }
  if (!(netreply_ && netreply_->hasRawHeader("Location"))) {
    cacheFileName_ = fileNameFromUrl(u);
  }
  if(netreply_){
    netreply_->blockSignals(true);
    netreply_.take()->deleteLater();
  }

  netreply_.reset(nam_->get(QNetworkRequest(u)));
  FQ_VERIFY(connect(netreply_.data(), SIGNAL(finished()), this, SLOT(httpDone())));
  FQ_VERIFY(connect(netreply_.data(), SIGNAL(downloadProgress(qint64, qint64)),this, SLOT(httpRead(qint64, qint64))));
  FQ_VERIFY(connect(netreply_.data(), SIGNAL(error( QNetworkReply::NetworkError)), this, SLOT(httpError(QNetworkReply::NetworkError))));
  FQ_VERIFY(connect(netreply_.data(), SIGNAL(metaDataChanged()), this, SLOT(httpResponse())));
}

void FQTermHttp::httpResponse() {
  if (netreply_->hasRawHeader("Location")) {
    // use rawHeader("Location") instead of header(QNetworkRequest::LocationHeader)
    // it works for both absolute and relative redirection
    QUrl u(netreply_->rawHeader("Location"));
    if (u.isRelative() ) {
      u=netreply_->url().resolved(u);
    }
    cacheFileName_ = fileNameFromUrl(u); // update filename
    getLink(u,isPreview_);
    return;
  }

  QString ValueString;
  QString filename;

  ValueString = netreply_->header(QNetworkRequest::ContentLengthHeader).toString();
  int FileLength = ValueString.toInt();

  QString headerFileName =
      parseContentDispositionFileName(netreply_->rawHeader("Content-Disposition"));
  if (!headerFileName.isEmpty()) {
    cacheFileName_ = headerFileName;
  }
  if (cacheFileName_.isEmpty()) {
    cacheFileName_ = fileNameFromUrl(netreply_->url());
  }
  //cacheFileName_ = encoding2unicode(cacheFileName_.toLatin1(), serverEncodingID_);
  filename = cacheFileName_;

  if (isPreview_) {
    cacheFileName_ = poolDir_ + cacheFileName_;

    QFileInfo fi(cacheFileName_);

    int i = 1;
    QFileInfo fi2 = fi;

    mutex_.lock();
    if (downloadMap_.find(cacheFileName_) == downloadMap_.end() && !fi2.exists()) { 
      downloadMap_[cacheFileName_] = FileLength;
    }
    while (fi2.exists()) {

      QMap<QString, int>::iterator ii;
      if ((ii = downloadMap_.find(cacheFileName_)) != downloadMap_.end()) { 
        if (ii.value() == FileLength) {
          mutex_.unlock();
          netreply_->abort();
          isExisting_ = true;
          emit headerReceived(this, filename);
          emit done(this);
          return;
        }
      }

      if (fi2.size() == FileLength) {
        mutex_.unlock();
        isExisting_ = true;
        emit headerReceived(this, filename);
        netreply_->abort();
        return;
      } else {
		    cacheFileName_ = QString("%1/%2(%3).%4").arg(fi.path())
								.arg(fi.completeBaseName()).arg(i).arg(fi.suffix());
        fi2.setFile(cacheFileName_);
        if (!fi2.exists()) {
          downloadMap_[cacheFileName_] = FileLength;
          break;
        }
        
        i++;
      }
    }
    mutex_.unlock();

    fi.setFile(cacheFileName_);

    QString strExt = fi.suffix().toLower();
    if (strExt == "jpg" || strExt == "jpeg" || strExt == "gif" || strExt == "mng"
        || strExt == "png" || strExt == "bmp") {
      isPreview_ = true;
    } else {
      isPreview_ = false;
    }
  } else {
    //getSaveFileName(cacheFileName_, NULL, strSave);
	  mutex_.lock();

	  FQTermFileDialog fileDialog(config_);
    QString strSave = fileDialog.getSaveName(cacheFileName_, "*");
	  mutex_.unlock();
    // no filename specified which means the user canceled this download
    if (strSave.isEmpty()) {
      netreply_->abort();
      emit done(this);
      return ;
    }
    cacheFileName_ = strSave;
  }

  emit headerReceived(this, filename);
}


void FQTermHttp::httpRead(qint64 done, qint64 total) {
  QByteArray ba = netreply_->readAll();
  QFile file(cacheFileName_);
  if (file.open(QIODevice::ReadWrite | QIODevice::Append)) {
    QDataStream ds(&file);
    ds.writeRawData(ba, ba.size());
    file.close();
  }
  if (total != 0) {
	//m_pDialog->setProgress(done,total);
    int p = done *100 / total;
    if (p - lastPercent_ >= 10 && isPreview_ && QFileInfo(cacheFileName_).suffix().toLower() == "jpg") {
      if (!previewEmitted) {
        emit previewImage(cacheFileName_,true, false);
        previewEmitted = true;
      } else {
        emit previewImage(cacheFileName_,false, false);
      }
      lastPercent_ = p;
    }
    emit percent(p);
  }
}

void FQTermHttp::httpDone() {
    mutex_.lock();
    downloadMap_.remove(cacheFileName_);
    mutex_.unlock();
    if (isPreview_) {
      emit previewImage(cacheFileName_, true, true);
    } else {
      emit message("Download one file successfully");
    }
    emit done(this);
}

void FQTermHttp::httpError(QNetworkReply::NetworkError code) {
    switch(code)
    {
    case QNetworkReply::OperationCanceledError:
      break;
    default:
      QMessageBox::critical(NULL, tr("Download Error"), tr("Failed to download file\n code=%1").arg(code));
      //deleteLater(); /*Not needed. http done will be called and this will cause a double free.
      //return;
      break;
    }
}

void FQTermHttp::setProxy(const QNetworkProxy & proxy) {
  nam_->setProxy(proxy);
}
}  // namespace FQTerm

#include "fqterm_http.moc"
