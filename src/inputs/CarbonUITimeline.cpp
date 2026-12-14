/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/**
 * @file  CarbonUITimeline.cpp
 * @brief CarbonUITimeline 实现（三态机、数码管刷新、播放定时器与帧刻度尺联动）。
 * @author CarbonUI
 * @date  2026-12-14
 * @version 见 include/CarbonUIVersion.h（工程版本唯一来源）
 * @ingroup carbonui
 *
 * @details
 * 录制计数用 QDateTime::currentMSecsSinceEpoch() 求差：时长来自真实时钟，
 * 总帧数由 "时长 × 帧率 / 1000" 推出，20ms 刷新一次数码管，停止时冻结在
 * 最后一帧的数值。播放用 QTimer 按文件帧率（1000/fps 毫秒）推进当前帧，
 * 当前帧是唯一数据源，帧刻度尺与 frameChanged() 都由它派生。
 *
 * 线程约定：只在 GUI 主线程使用。
 */

#include "CarbonUITimeline.h"

#include <functional>

#include "CarbonUIQScrollBar.h"

#include <QtCore/QDateTime>
#include <QtCore/QSignalBlocker>
#include <QtCore/QtMath>
#include <QtCore/QTimer>
#include <QtGui/QFontMetrics>
#include <QtGui/QIcon>
#include <QtGui/QMouseEvent>
#include <QtGui/QPainter>
#include <QtGui/QPen>
#include <QtGui/QPixmap>
#include <QtGui/QPolygon>
#include <QtGui/QPolygonF>
#include <QtWidgets/QActionGroup>
#include <QtWidgets/QFrame>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QSizePolicy>
#include <QtWidgets/QVBoxLayout>

namespace {
/// 默认可选录制帧率数组：后续新增帧率（如 24、120）直接在这里追加即可。
const int kDefaultFrameRates[] = {30, 60};
/// 帧率数组为空时的兜底值（折中 30/60 fps 的常用档位）。
constexpr int kDefaultFrameRate = 30;
/// 录制计数刷新间隔（毫秒）：数码管毫秒位足够顺滑，又不至于频繁重绘。
constexpr int kRecordTickIntervalMs = 20;
/// 录制帧数上限：7 位十进制（60 fps 下约 46 小时），更长的录制按上限截断。
constexpr qint64 kMaxDisplayFrames = 9999999;

/// @brief 空状态（未载入文件）时时间码换算使用的默认帧率。
constexpr int kPlaceholderFps = 30;

/**
 * @brief 把 0 基帧序号换算成「时:分:秒:帧」时间码。
 * @param[in] frameIndex 0 基帧序号（第 1 帧为 0）。
 * @param[in] fps        帧率，非正数按 1 处理。
 * @return 形如 "0:00:03:07" 的时间码。
 */
QString timecodeForFrameIndex(qint64 frameIndex, int fps) {
	const int safeFps = qMax(1, fps);
	const qint64 index = qMax<qint64>(0, frameIndex);
	const qint64 totalSeconds = index / safeFps;
	return QStringLiteral("%1:%2:%3:%4")
	    .arg(totalSeconds / 3600)
	    .arg((totalSeconds / 60) % 60, 2, 10, QLatin1Char('0'))
	    .arg(totalSeconds % 60, 2, 10, QLatin1Char('0'))
	    .arg(index % safeFps, 2, 10, QLatin1Char('0'));
}

/**
 * @brief 传输条图标：形状用矢量路径直接编码在代码里，不依赖图片文件。
 * @details 形状按 MotionBuilder 传输条图标在 8px 高的逻辑坐标系里描述，运行时以
 *          4 倍分辨率抗锯齿渲染成图标，避免逐像素点阵放大后的锯齿。
 */
enum class TransportIcon {
	FirstFrame, ///< 快进到第一帧：两个左向三角。
	PrevFrame,  ///< 上一帧：竖条 + 左向三角（强调色）。
	Play,       ///< 播放：右向三角。
	Pause,      ///< 暂停：两根竖条。
	NextFrame,  ///< 下一帧：右向三角 + 竖条（强调色）。
	LastFrame,  ///< 快进到最后一帧：两个右向三角。
	Loop,       ///< 循环播放：两条带箭头的折线。
	Settings,   ///< 设置：齿轮。
	Record,     ///< 录制：实心圆圈（空闲）。
	StopRecord  ///< 停止录制：实心方块（录制中）。
};

/// 录制按钮着色：空闲/录制中为红色，不可用为灰色。
const QColor kRecordColor(QStringLiteral("#e04b4b"));

/// 传输条上控件的统一高度（录制按钮、时间框、图标按钮同高）。
constexpr int kTransportControlHeight = 30;

/// 传输条图标相对 8px 高基础坐标系的放大倍数。
constexpr double kTransportIconScale = 1.5;

/// @brief 图标在基础坐标系里的尺寸（像素）。
QSize transportIconBaseSize(TransportIcon icon) {
	switch (icon) {
	case TransportIcon::FirstFrame:
	case TransportIcon::LastFrame:
		return QSize(14, 8);
	case TransportIcon::PrevFrame:
	case TransportIcon::NextFrame:
		return QSize(10, 8);
	case TransportIcon::Play:
	case TransportIcon::Pause:
		return QSize(9, 8);
	case TransportIcon::Loop:
		return QSize(17, 11);
	case TransportIcon::Settings:
	case TransportIcon::Record:
	case TransportIcon::StopRecord:
		return QSize(16, 16);
	}
	return QSize(8, 8);
}

/// @brief 图标放大后的逻辑尺寸（像素），与按钮的 iconSize 一致。
QSize transportIconSize(TransportIcon icon) {
	const QSize base = transportIconBaseSize(icon);
	return QSize(qCeil(base.width() * kTransportIconScale),
	             qCeil(base.height() * kTransportIconScale));
}

/// 传输条图标着色：普通为浅灰，逐帧按钮为强调蓝，禁用时变暗。
const QColor kTransportIconColor(QStringLiteral("#cdcdcd"));
const QColor kTransportAccentColor(QStringLiteral("#009ee8"));
const QColor kTransportDisabledColor(QStringLiteral("#616161"));

/**
 * @brief 把矢量图标渲染成抗锯齿图标（4 倍像素 + devicePixelRatio=4）。
 * @param[in] icon  图标种类。
 * @param[in] color 着色。
 * @return 透明背景、逻辑尺寸等于 transportIconSize() 的图标。
 */
QIcon makeTransportIcon(TransportIcon icon, const QColor& color) {
	const int scale = 4;
	const QSize logical = transportIconSize(icon);
	QPixmap pixmap(logical.width() * scale, logical.height() * scale);
	pixmap.setDevicePixelRatio(scale);
	pixmap.fill(Qt::transparent);
	QPainter painter(&pixmap);
	painter.setRenderHint(QPainter::Antialiasing, true);
	// 形状仍按 8px 高的基础坐标系描述，这里整体放大到按钮尺寸。
	painter.scale(kTransportIconScale, kTransportIconScale);
	painter.setPen(Qt::NoPen);
	painter.setBrush(color);
	const auto triangle = [&painter](const QPointF& a, const QPointF& b, const QPointF& c) {
		painter.drawPolygon(QPolygonF(QVector<QPointF>{a, b, c}));
	};
	switch (icon) {
	case TransportIcon::FirstFrame:
		triangle(QPointF(0, 4), QPointF(6, 0.5), QPointF(6, 7.5));
		triangle(QPointF(7, 4), QPointF(13, 0.5), QPointF(13, 7.5));
		break;
	case TransportIcon::PrevFrame:
		painter.drawRect(QRectF(0, 0.5, 1.6, 7));
		triangle(QPointF(2.4, 4), QPointF(9.5, 0.5), QPointF(9.5, 7.5));
		break;
	case TransportIcon::Play:
		triangle(QPointF(1, 0.5), QPointF(8.5, 4), QPointF(1, 7.5));
		break;
	case TransportIcon::Pause:
		painter.drawRect(QRectF(1, 0.5, 2.4, 7));
		painter.drawRect(QRectF(5.6, 0.5, 2.4, 7));
		break;
	case TransportIcon::NextFrame:
		triangle(QPointF(0.5, 0.5), QPointF(7.6, 4), QPointF(0.5, 7.5));
		painter.drawRect(QRectF(8.4, 0.5, 1.6, 7));
		break;
	case TransportIcon::LastFrame:
		triangle(QPointF(6, 4), QPointF(0, 0.5), QPointF(0, 7.5));
		triangle(QPointF(13, 4), QPointF(7, 0.5), QPointF(7, 7.5));
		break;
	case TransportIcon::Loop: {
		// 上半圈从左侧短竖线沿顶边向右，箭头在右端指向右；
		// 下半圈从右侧短竖线沿底边向左，箭头在左端指向左。
		QPen pen(color, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
		painter.setPen(pen);
		painter.drawPolyline(
		    QPolygonF(QVector<QPointF>{QPointF(2, 6), QPointF(2, 2.5), QPointF(13.5, 2.5)}));
		painter.drawPolyline(
		    QPolygonF(QVector<QPointF>{QPointF(15, 5), QPointF(15, 8.5), QPointF(3.5, 8.5)}));
		painter.setPen(Qt::NoPen);
		triangle(QPointF(16.5, 2.5), QPointF(12.5, 0), QPointF(12.5, 5));
		triangle(QPointF(0.5, 8.5), QPointF(4.5, 6), QPointF(4.5, 11));
		break;
	}
	case TransportIcon::Settings: {
		// 齿轮：8 个齿（粗线段）+ 外圈圆盘，中心用 Clear 模式挖出圆孔。
		const QPointF center(8, 8);
		QPen toothPen(color, 3.2, Qt::SolidLine, Qt::FlatCap);
		painter.setPen(toothPen);
		for (int i = 0; i < 8; ++i) {
			const double angle = qDegreesToRadians(static_cast<double>(i * 45));
			const QPointF direction(qCos(angle), qSin(angle));
			painter.drawLine(QLineF(center + direction * 4.0, center + direction * 7.3));
		}
		painter.setPen(Qt::NoPen);
		painter.drawEllipse(center, 5.2, 5.2);
		painter.setCompositionMode(QPainter::CompositionMode_Clear);
		painter.drawEllipse(center, 2.3, 2.3);
		break;
	}
	case TransportIcon::Record:
		painter.drawEllipse(QPointF(8, 8), 6.5, 6.5);
		break;
	case TransportIcon::StopRecord:
		painter.drawRoundedRect(QRectF(1.8, 1.8, 12.4, 12.4), 2.0, 2.0);
		break;
	}
	return QIcon(pixmap);
}

/// @brief 创建传输条上的一个图标按钮（无边框，外观由控件 QSS 决定）。
QPushButton* makeTransportButton(QWidget* parent, const QString& objectName) {
	auto* button = new QPushButton(parent);
	button->setObjectName(objectName);
	button->setFixedSize(kTransportControlHeight, kTransportControlHeight);
	button->setFocusPolicy(Qt::NoFocus);
	return button;
}

/**
 * @brief MotionBuilder 风格帧刻度尺：保留 QScrollBar 值语义，自绘刻度/播放头/当前帧标记。
 *
 * @details 帧号为红色三角+红色数字并跟随当前帧；蓝色竖线为播放头，居中于当前帧
 *          下方的黑框内。点击/拖动直接按像素定位到对应帧，发射原有的
 *          sliderPressed() / sliderReleased()，因此宿主仍用 QScrollBar 的接口连接。
 */
class TimelineRuler : public CarbonUIQScrollBar {
  public:
	/// @brief 构造 46px 高的水平刻度尺（上部刻度、下部当前帧黑框）。
	explicit TimelineRuler(QWidget* parent = nullptr) : CarbonUIQScrollBar(Qt::Horizontal, parent) {
		setFixedHeight(46);
		setMouseTracking(true);
		setAttribute(Qt::WA_OpaquePaintEvent);
	}

  public:
	/// @brief 刻度标注单位：true 为时间码模式（由宿主 CarbonUITimeline 同步）。
	bool timecodeUnits = false;

	/// @brief 时间码换算使用的帧率（由宿主 CarbonUITimeline 同步）。
	int fps = kPlaceholderFps;

  protected:
	/// @brief 绘制背景、帧号、刻度、基线、蓝色播放头/黑框与红色当前帧三角+帧号。
	void paintEvent(QPaintEvent*) override {
		QPainter painter(this);
		const QRect area = rect();
		const bool active = isEnabled();
		painter.fillRect(area, QColor(active ? "#3a3a3a" : "#333333"));

		const int left = 4;
		const int right = area.width() - 4;
		const int widthPx = qMax(1, right - left);
		const int lo = minimum();
		const int hi = maximum();
		// 无播放数据时画 0..100 的占位刻度，和 MotionBuilder 空时间线一致；
		// 播放态刻度用 1 基帧号，与界面帧号（1..totalFrames）保持一致。
		const bool placeholder = hi <= lo;
		const int scaleLo = placeholder ? lo : lo + 1;
		const int scaleHi = placeholder ? 100 : hi + 1;
		const int frameSpan = qMax(1, scaleHi - scaleLo);
		// 每帧占多少像素：大范围（最多 100 万帧）也能选出稀疏的帧号间隔。
		const double pxPerFrame = static_cast<double>(widthPx) / frameSpan;
		const int currentFrame = placeholder ? value() : value() + 1;

		// 标注单位：帧模式只按 5 / 10 / 20 / 25 / 50 … 帧的整数倍标注，例如
		// 1 5 10 15 或 1 10 20 30；时间码模式按 10 / 20 / 30 帧、整秒、整分 …
		// 标注时间码。都从候选表里挑第一个让标签间距足够宽的间隔。
		const bool timecodeUnits = this->timecodeUnits;
		const int fps = qMax(1, this->fps);
		QVector<int> steps;
		if (timecodeUnits) {
			const int secondSteps[] = {1,   2,   5,    10,   15,    30,    60,     120,
			                           300, 600, 1800, 3600, 18000, 36000, 360000, 3600000};
			steps << 10 << 20 << 30;
			for (int seconds : secondSteps) {
				steps << fps * seconds;
			}
		} else {
			steps << 5 << 10 << 20 << 25 << 50 << 100 << 200 << 250 << 500 << 1000 << 2000 << 2500
			      << 5000 << 10000 << 20000 << 25000 << 50000 << 100000 << 200000 << 250000
			      << 500000 << 1000000 << 2000000 << 2500000 << 5000000;
		}
		const double minLabelSpacing = timecodeUnits ? 62.0 : 34.0;
		int major = steps.front();
		for (int step : steps) {
			if (step * pxPerFrame >= minLabelSpacing) {
				major = step;
				break;
			}
			major = step;
		}
		const auto labelForFrame = [&](int frame) {
			return timecodeUnits ? timecodeForFrameIndex(frame - scaleLo, fps)
			                     : QString::number(frame);
		};

		QFont tickFont = font();
		tickFont.setPixelSize(9);
		painter.setFont(tickFont);
		const int headX = left + qRound((value() - lo) * pxPerFrame);
		// 当前帧红色标签的区域：与它有任何重叠的刻度数字整条不画，避免只露出
		// 半截数字被误读成别的数（例如 39 与 40 叠在一起看成 "390"）。
		const QString currentText = labelForFrame(currentFrame);
		QFont currentFont = tickFont;
		currentFont.setBold(true);
		const int labelWidth = QFontMetrics(currentFont).horizontalAdvance(currentText) + 4;
		const int labelX = qBound(0, headX - labelWidth / 2, qMax(0, area.width() - labelWidth));
		const QRect currentLabelRect(labelX - 2, 0, labelWidth + 4, 13);
		const auto drawMajorTick = [&](int frame) {
			const int x = left + qRound((frame - scaleLo) * pxPerFrame);
			if (x > right) {
				return false;
			}
			// 当前帧的标签留给红色帧号绘制；被红色标签区域盖住的刻度数字整条隐藏。
			const QString text = labelForFrame(frame);
			// 两端的标签按实际文字宽度钳制，避免被控件边界裁掉。
			const int textWidth = painter.fontMetrics().horizontalAdvance(text) + 4;
			const int textX = qBound(0, x - textWidth / 2, qMax(0, area.width() - textWidth));
			const QRect textRect(textX, 0, textWidth, 13);
			if (frame != currentFrame && !textRect.intersects(currentLabelRect)) {
				painter.setPen(QColor(active ? "#d0d0d0" : "#a0a0a0"));
				painter.drawText(textRect, Qt::AlignHCenter | Qt::AlignVCenter, text);
			}
			painter.setPen(QColor(active ? "#909090" : "#606060"));
			painter.drawLine(x, 20, x, 27);
			return true;
		};
		// 时间码模式从第 0 帧序号（0:00:00:00）开始标注；帧模式的起始帧（播放态
		// 为 1）不是单位整数倍，单独画一次，其后从第一个整数倍开始。
		int startIndex = 0;
		if (!timecodeUnits) {
			if ((scaleLo % major) != 0) {
				drawMajorTick(scaleLo);
			}
			startIndex = ((scaleLo + major - 1) / major) * major - scaleLo;
		}
		for (int index = startIndex; index <= frameSpan; index += major) {
			if (!drawMajorTick(scaleLo + index)) {
				break;
			}
		}

		const int minor = qMax(1, major / 5);
		for (int index = minor; index < frameSpan; index += minor) {
			if ((index % major) == 0) {
				continue;
			}
			const int x = left + qRound(index * pxPerFrame);
			if (x > right) {
				break;
			}
			painter.setPen(QColor(active ? "#6f6f6f" : "#555555"));
			painter.drawLine(x, 25, x, 27);
		}

		painter.setPen(QColor("#222222"));
		painter.drawLine(left, 28, right, 28);

		const QColor blue(active ? "#009ee8" : "#5c95b5");
		// 当前帧黑框放在刻度下方的独立一条，不遮挡上方帧号与刻度。
		const int boxWidth = 14;
		const int boxTop = 30;
		const int boxX = qBound(0, headX - boxWidth / 2, qMax(0, area.width() - boxWidth));
		const int centerX = boxX + boxWidth / 2;
		const QRect box(boxX, boxTop, boxWidth, area.height() - boxTop - 1);
		painter.fillRect(box, QColor("#3b3b3b"));
		painter.setPen(QPen(QColor("#000000"), 2));
		painter.drawRect(QRect(box.x() + 1, box.y() + 1, box.width() - 2, box.height() - 2));
		// 蓝线是当前帧播放头，严格按黑框中心绘制，避免视觉上偏向一侧。
		painter.fillRect(centerX - 1, boxTop, 2, area.height() - boxTop - 1, blue);

		// 当前帧号用红色粗体覆盖在刻度文字上，红色三角指向播放头。
		// 标签位置在上方已按实际文字宽度算好（labelX / labelWidth）。
		painter.setFont(currentFont);
		painter.setPen(QColor("#e04b4b"));
		// 先铺一层底色彻底盖掉可能重合的刻度文字，再画红色帧号。
		painter.fillRect(QRect(labelX, 0, labelWidth, 13), QColor(active ? "#3a3a3a" : "#333333"));
		painter.drawText(QRect(labelX, 0, labelWidth, 12), Qt::AlignHCenter | Qt::AlignVCenter,
		                 currentText);
		const int markerX = qBound(5, centerX, qMax(5, area.width() - 5));
		QPolygon marker;
		marker << QPoint(markerX - 5, 12) << QPoint(markerX + 5, 12) << QPoint(markerX, 19);
		painter.setPen(Qt::NoPen);
		painter.setBrush(QColor("#e04b4b"));
		painter.drawPolygon(marker);
	}

	/// @brief 左键按下：发 sliderPressed() 并跳到点击位置对应帧。
	void mousePressEvent(QMouseEvent* event) override {
		if (event->button() != Qt::LeftButton) {
			return;
		}
		setSliderDown(true);
		emit sliderPressed();
		jumpTo(event->pos().x());
		event->accept();
	}

	/// @brief 按住拖动：连续定位帧号。
	void mouseMoveEvent(QMouseEvent* event) override {
		if (isSliderDown() && (event->buttons() & Qt::LeftButton)) {
			jumpTo(event->pos().x());
		}
		event->accept();
	}

	/// @brief 左键释放：发 sliderReleased() 结束本次拖动。
	void mouseReleaseEvent(QMouseEvent* event) override {
		if (event->button() == Qt::LeftButton && isSliderDown()) {
			setSliderDown(false);
			emit sliderReleased();
		}
		event->accept();
	}

  private:
	/// @brief 把横坐标换算成 0 基帧号并写入 value()。
	void jumpTo(int x) {
		const int left = 4;
		const int span = qMax(1, width() - 8);
		const double ratio = qBound(0.0, static_cast<double>(x - left) / span, 1.0);
		setValue(minimum() + qRound(ratio * static_cast<double>(maximum() - minimum())));
	}
};
} // namespace

/**
 * @brief 构造时间轴控件（详见 CarbonUITimeline.h）。
 */
CarbonUITimeline::CarbonUITimeline(QWidget* parent) : QWidget(parent) {
	recordTimer_ = new QTimer(this);
	recordTimer_->setTimerType(Qt::PreciseTimer);
	playbackTimer_ = new QTimer(this);
	playbackTimer_->setTimerType(Qt::PreciseTimer);

	buildUi();
	connectSignals();
	setLabels(labels_);
	refreshFrameUi();
}

/**
 * @brief 查询当前状态（详见 CarbonUITimeline.h）。
 */
CarbonUITimeline::State CarbonUITimeline::state() const {
	return state_;
}

/**
 * @brief 查询可选录制帧率列表（详见 CarbonUITimeline.h）。
 */
QVector<int> CarbonUITimeline::supportedFrameRates() const {
	return frameRates_;
}

/**
 * @brief 整组替换可选录制帧率（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::setRecordingFrameRates(const QVector<int>& rates) {
	frameRates_.clear();
	for (int rate : rates) {
		if (rate > 0 && !frameRates_.contains(rate)) {
			frameRates_.append(rate);
		}
	}
	if (frameRates_.isEmpty()) {
		frameRates_.append(kDefaultFrameRate);
	}

	const int previousRate = recordFps_;
	// 当前帧率若仍在列表中则保留，否则选中第一项。
	recordFps_ = frameRates_.contains(previousRate) ? previousRate : frameRates_.front();
	rebuildFpsMenuSection();
}

/**
 * @brief 选择录制帧率（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::setRecordingFrameRate(int fps) {
	if (fps <= 0) {
		return;
	}
	const bool added = !frameRates_.contains(fps);
	if (added) {
		frameRates_.append(fps);
	}
	recordFps_ = fps;
	if (added) {
		rebuildFpsMenuSection();
	} else {
		syncFpsMenuChecks();
	}
}

/**
 * @brief 让设置菜单「帧率」分组的勾选与当前帧率一致（不重建菜单项）。
 */
void CarbonUITimeline::syncFpsMenuChecks() {
	for (QAction* action : fpsSectionActions_) {
		if (action->data().isValid()) {
			action->setChecked(action->data().toInt() == recordFps_);
		}
	}
}

/**
 * @brief 按可选帧率列表重建设置菜单的「帧率」分组并勾选当前帧率。
 */
void CarbonUITimeline::rebuildFpsMenuSection() {
	if (settingsMenu_ == nullptr) {
		return;
	}
	for (QAction* action : fpsSectionActions_) {
		settingsMenu_->removeAction(action);
		action->deleteLater();
	}
	fpsSectionActions_.clear();
	fpsSectionActions_ << settingsMenu_->addSeparator();
	fpsSectionTitleAction_ = settingsMenu_->addAction(labels_.frameRate);
	fpsSectionTitleAction_->setObjectName(QStringLiteral("timelineFpsSectionAction"));
	fpsSectionTitleAction_->setEnabled(false);
	fpsSectionActions_ << fpsSectionTitleAction_;
	for (int rate : frameRates_) {
		QAction* action = settingsMenu_->addAction(QStringLiteral("%1 fps").arg(rate));
		action->setObjectName(QStringLiteral("timelineFpsAction_%1").arg(rate));
		action->setData(rate);
		action->setCheckable(true);
		action->setChecked(rate == recordFps_);
		action->setActionGroup(fpsGroup_);
		connect(action, &QAction::triggered, this, [this, rate] { setRecordingFrameRate(rate); });
		action->setEnabled(state_ == State::Recorded);
		fpsSectionActions_ << action;
	}
}

/**
 * @brief 查询当前录制帧率（详见 CarbonUITimeline.h）。
 */
int CarbonUITimeline::recordingFrameRate() const {
	return recordFps_;
}

/**
 * @brief 查询录制时长（详见 CarbonUITimeline.h）。
 */
qint64 CarbonUITimeline::recordingElapsedMs() const {
	return frozenElapsedMs_;
}

/**
 * @brief 查询录制总帧数（详见 CarbonUITimeline.h）。
 */
int CarbonUITimeline::recordingFrames() const {
	return frozenFrames_;
}

/**
 * @brief 导入外部文件的播放参数（详见 CarbonUITimeline.h）。
 */
bool CarbonUITimeline::loadPlayback(int totalFrames, double frameRate, const QString& fileName) {
	playbackTimer_->stop();
	if (totalFrames <= 0 || frameRate <= 0.0) {
		clearPlayback();
		return false;
	}

	playbackTotalFrames_ = totalFrames;
	playbackFps_ = frameRate;
	playbackFileName_ = fileName;
	static_cast<TimelineRuler*>(frameScrollBar_)->fps = rulerFps();
	currentFrame_ = 1;
	{
		// 重设范围时旧取值会被裁剪并发出 valueChanged，需屏蔽，否则当前帧
		// 会被改写成裁剪后的旧值而不是第一帧。
		const QSignalBlocker blocker(frameScrollBar_);
		frameScrollBar_->setRange(0, playbackTotalFrames_ - 1);
		frameScrollBar_->setValue(0);
	}
	refreshFrameUi();
	setState(State::Playing);
	emit frameChanged(currentFrame_);
	return true;
}

/**
 * @brief 清空播放数据（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::clearPlayback() {
	playbackTimer_->stop();
	playbackTotalFrames_ = 0;
	playbackFps_ = 0.0;
	playbackFileName_.clear();
	static_cast<TimelineRuler*>(frameScrollBar_)->fps = rulerFps();
	currentFrame_ = 0;
	frameScrollBar_->setRange(0, 0);
	{
		const QSignalBlocker blocker(frameScrollBar_);
		frameScrollBar_->setValue(0);
	}
	refreshFrameUi();
	if (state_ == State::Playing) {
		setState(State::Recorded);
	}
	emit frameChanged(0);
}

/**
 * @brief 查询当前文件总帧数（详见 CarbonUITimeline.h）。
 */
int CarbonUITimeline::totalFrames() const {
	return playbackTotalFrames_;
}

/**
 * @brief 查询文件规定的播放帧率（详见 CarbonUITimeline.h）。
 */
double CarbonUITimeline::playbackFrameRate() const {
	return playbackFps_;
}

/**
 * @brief 查询当前帧号（详见 CarbonUITimeline.h）。
 */
int CarbonUITimeline::currentFrame() const {
	return currentFrame_;
}

/**
 * @brief 查询已导入文件的路径或标识（详见 CarbonUITimeline.h）。
 */
QString CarbonUITimeline::playbackFileName() const {
	return playbackFileName_;
}

/**
 * @brief 定位到指定帧（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::setCurrentFrame(int frame) {
	if (playbackTotalFrames_ <= 0) {
		return;
	}
	const int target = qBound(1, frame, playbackTotalFrames_);
	frameScrollBar_->setValue(target - 1);
	// 滚动条被阻塞或取值未变时 valueChanged 不会触发，这里兜底保证不漏帧号。
	if (currentFrame_ != target) {
		currentFrame_ = target;
		refreshFrameUi();
		emit frameChanged(currentFrame_);
	}
}

/**
 * @brief 暂停播放并回到第一帧（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::resetPlayback() {
	if (state_ != State::Playing || playbackTotalFrames_ <= 0) {
		return;
	}
	setPlaying(false);
	setCurrentFrame(1);
}

/**
 * @brief 暂停播放并回到当前文件的最后一帧（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::goToLastFrame() {
	if (state_ != State::Playing || playbackTotalFrames_ <= 0) {
		return;
	}
	setPlaying(false);
	setCurrentFrame(playbackTotalFrames_);
}

/**
 * @brief 开关循环播放（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::setLoopPlayback(bool loop) {
	loopPlayback_ = loop;
	updateTransportIcons();
}

/**
 * @brief 查询是否循环播放（详见 CarbonUITimeline.h）。
 */
bool CarbonUITimeline::isLoopPlayback() const {
	return loopPlayback_;
}

/**
 * @brief 前进一帧（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::nextFrame() {
	if (state_ != State::Playing || playbackTotalFrames_ <= 0) {
		return;
	}
	setCurrentFrame(qMin(playbackTotalFrames_, currentFrame_ + 1));
}

/**
 * @brief 后退一帧（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::previousFrame() {
	if (state_ != State::Playing || playbackTotalFrames_ <= 0) {
		return;
	}
	setCurrentFrame(qMax(1, currentFrame_ - 1));
}

/**
 * @brief 开始或暂停自动播放（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::setPlaying(bool playing) {
	if (state_ != State::Playing || playbackTotalFrames_ <= 0 || playbackFps_ <= 0.0) {
		return;
	}
	if (playing) {
		if (currentFrame_ >= playbackTotalFrames_) {
			setCurrentFrame(1);
		}
		playbackTimer_->setInterval(qMax(1, qRound(1000.0 / playbackFps_)));
		playbackTimer_->start();
	} else {
		playbackTimer_->stop();
	}
	syncUiForState();
}

/**
 * @brief 查询自动播放是否正在运行（详见 CarbonUITimeline.h）。
 */
bool CarbonUITimeline::isPlaying() const {
	return playbackTimer_ != nullptr && playbackTimer_->isActive();
}

/**
 * @brief 整组替换按钮与说明文字（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::setLabels(const CarbonUITimelineLabels& labels) {
	labels_ = labels;
	// 传输条图标按钮用提示文字承载文案（按钮本身只显示图标）。
	resetButton_->setToolTip(labels_.reset);
	previousButton_->setToolTip(labels_.previousFrame);
	nextButton_->setToolTip(labels_.nextFrame);
	lastFrameButton_->setToolTip(labels_.lastFrame);
	loopButton_->setToolTip(labels_.loop);
	timecodeLabel_->setToolTip(labels_.timecode);
	frameLabel_->setToolTip(labels_.frameIndex);
	settingsButton_->setToolTip(labels_.settings);
	retranslateSettingsMenu();
	syncUiForState();
}

/**
 * @brief 录制按钮点击（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::onRecordButtonClicked() {
	if (state_ == State::Recording) {
		stopRecording();
	} else if (state_ == State::Recorded) {
		startRecording();
	}
}

/**
 * @brief 录制计时刷新（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::onRecordTick() {
	if (!recordingActive_) {
		return;
	}
	const qint64 elapsed = qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - recordStartMs_);
	frozenElapsedMs_ = elapsed;
	frozenFrames_ = static_cast<int>(qMin(kMaxDisplayFrames, elapsed * recordFps_ / 1000));
}

/**
 * @brief 自动播放定时器到点（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::onPlaybackTick() {
	if (currentFrame_ >= playbackTotalFrames_) {
		if (loopPlayback_) {
			// 循环播放：末帧之后回到第一帧继续，不发出 playbackFinished()。
			setCurrentFrame(1);
			return;
		}
		playbackTimer_->stop();
		syncUiForState();
		emit playbackFinished();
		return;
	}
	setCurrentFrame(currentFrame_ + 1);
	if (currentFrame_ >= playbackTotalFrames_ && !loopPlayback_) {
		playbackTimer_->stop();
		syncUiForState();
		emit playbackFinished();
	}
}

/**
 * @brief 水平滚动条取值变化（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::onFrameScrollBarValueChanged(int value) {
	if (state_ != State::Playing || playbackTotalFrames_ <= 0) {
		return;
	}
	const int frame = qBound(1, value + 1, playbackTotalFrames_);
	if (frame == currentFrame_) {
		return;
	}
	currentFrame_ = frame;
	refreshFrameUi();
	emit frameChanged(currentFrame_);
}

/**
 * @brief 装配 MotionBuilder 风格紧凑传输条：控件、布局与样式。
 * @details 固定 108px 高，分两行：上行为 transport 按钮 | 帧率 | 数码管 | 帧号，
 *          下行为整宽的 MotionBuilder 帧刻度尺（上部帧号/刻度，下部黑框内的
 *          蓝色播放头与红色当前帧三角+帧号）。四个播放按钮用 CarbonUI 分段
 *          圆角拼成一组，刻度尺独占一行后宽度随宿主窗口伸展，便于嵌入 3D
 *          软件底部使用。
 */
void CarbonUITimeline::buildUi() {
	setObjectName(QStringLiteral("carbonUITimeline"));
	setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	setFixedHeight(108);
	setStyleSheet(QStringLiteral(
	    "#carbonUITimeline { background-color: #2e2e2e; border: 1px solid #555555;"
	    " border-radius: 3px; }"
	    "QLabel { color: #9a9a9a; font-size: 10px; }"
	    "QLabel#timelineFrameIndexLabel { color: #dcdcdc; font-size: 13px;"
	    " font-weight: bold; }"
	    "QWidget#timelineTransportBar { background-color: #3b3b3b;"
	    " border-radius: 7px; }"
	    "QLabel#timelineTimecodeLabel, QLabel#timelineFrameLabel { background-color: #2e2e2e;"
	    " color: #cdcdcd; border-radius: 5px; padding: 0 8px;"
	    " font-size: 13px; font-weight: bold; }"
	    "QWidget#timelineTransportBar QPushButton { background-color: transparent;"
	    " border: none; border-radius: 3px; padding: 0; }"
	    "QWidget#timelineTransportBar QPushButton:hover { background-color: #484848; }"
	    "QWidget#carbonUITimeline QPushButton#timelineRecordButton { background-color: transparent;"
	    " border: none; border-radius: 3px; padding: 0; }"
	    "QWidget#carbonUITimeline QPushButton#timelineRecordButton:hover {"
	    " background-color: #484848; }"
	    "QWidget#timelineTransportBar QPushButton#timelineLoopButton {"
	    " border: 1px solid transparent; }"
	    "QWidget#timelineTransportBar QPushButton#timelineLoopButton:checked {"
	    " border-color: #a8a8a8; background-color: #2e2e2e; }"
	    "QMenu#timelineSettingsMenu { background-color: #2e2e2e; border: 1px solid #5a5a5a;"
	    " padding: 4px 0; }"
	    "QMenu#timelineSettingsMenu::item { color: #d0d0d0; padding: 5px 28px 5px 12px; }"
	    "QMenu#timelineSettingsMenu::item:selected { background-color: #009ee8;"
	    " color: #ffffff; }"
	    "QMenu#timelineSettingsMenu::item:disabled { color: #8a8a8a; }"
	    "QMenu#timelineSettingsMenu::indicator { width: 12px; height: 12px;"
	    " border: 1px solid #8a8a8a; border-radius: 6px; background-color: transparent;"
	    " margin-left: 8px; }"
	    "QMenu#timelineSettingsMenu::indicator:checked { background-color: #009ee8;"
	    " border-color: #009ee8; }"
	    "QMenu#timelineSettingsMenu::indicator:disabled { border-color: #555555; }"));

	auto* root = new QVBoxLayout(this);
	root->setContentsMargins(8, 5, 8, 5);
	root->setSpacing(4);

	auto* topRow = new QHBoxLayout;
	topRow->setSpacing(6);
	// 录制按钮是图标按钮（与设置按钮同尺寸）：红色圆圈 = 空闲，红色方块 =
	// 录制中，灰色圆圈 = 不可用（播放态）。
	recordButton_ = makeTransportButton(this, QStringLiteral("timelineRecordButton"));
	topRow->addWidget(recordButton_, 0, Qt::AlignVCenter);

	// MotionBuilder 风格传输条：时间码 | 第一帧 | 上一帧 | 播放/暂停 | 下一帧 |
	// 最后一帧 | 循环播放，整体放在一个深色圆角条里，图标由代码内矢量路径绘制。
	auto* transportBar = new QWidget(this);
	transportBar->setObjectName(QStringLiteral("timelineTransportBar"));
	transportBar->setAttribute(Qt::WA_StyledBackground, true);
	// 传输条外框比内部控件高 4px（上下各留 2px），内部控件与录制按钮同高。
	transportBar->setFixedHeight(kTransportControlHeight + 4);
	auto* transport = new QHBoxLayout(transportBar);
	transport->setContentsMargins(4, 2, 4, 2);
	transport->setSpacing(3);
	timecodeLabel_ = new QLabel(transportBar);
	timecodeLabel_->setObjectName(QStringLiteral("timelineTimecodeLabel"));
	timecodeLabel_->setAlignment(Qt::AlignCenter);
	timecodeLabel_->setFixedHeight(kTransportControlHeight);
	transport->addWidget(timecodeLabel_);
	// 时间框右侧的「当前帧 / 总帧数」框：高度、字号、圆角与时间框相同。
	frameLabel_ = new QLabel(transportBar);
	frameLabel_->setObjectName(QStringLiteral("timelineFrameLabel"));
	frameLabel_->setAlignment(Qt::AlignCenter);
	frameLabel_->setFixedHeight(kTransportControlHeight);
	transport->addWidget(frameLabel_);
	transport->addSpacing(4);
	resetButton_ = makeTransportButton(transportBar, QStringLiteral("timelineResetButton"));
	previousButton_ = makeTransportButton(transportBar, QStringLiteral("timelinePrevFrameButton"));
	playButton_ = makeTransportButton(transportBar, QStringLiteral("timelinePlayButton"));
	nextButton_ = makeTransportButton(transportBar, QStringLiteral("timelineNextFrameButton"));
	lastFrameButton_ = makeTransportButton(transportBar, QStringLiteral("timelineLastFrameButton"));
	loopButton_ = makeTransportButton(transportBar, QStringLiteral("timelineLoopButton"));
	loopButton_->setCheckable(true);
	transport->addWidget(resetButton_);
	transport->addWidget(previousButton_);
	transport->addWidget(playButton_);
	transport->addWidget(nextButton_);
	transport->addWidget(lastFrameButton_);
	transport->addSpacing(4);
	transport->addWidget(loopButton_);
	transport->addSpacing(4);
	settingsButton_ = makeTransportButton(transportBar, QStringLiteral("timelineSettingsButton"));
	transport->addWidget(settingsButton_);
	topRow->addWidget(transportBar, 0, Qt::AlignVCenter);

	// 可选录制帧率：不在顶栏显示下拉框，统一放进设置菜单的「帧率」分组。
	QVector<int> defaultRates;
	for (int rate : kDefaultFrameRates) {
		defaultRates.append(rate);
	}
	setRecordingFrameRates(defaultRates);

	topRow->addStretch(1);
	root->addLayout(topRow);

	// 帧刻度尺独占一行，铺满控件宽度（参考 MotionBuilder 的时间标尺）。
	frameScrollBar_ = new TimelineRuler(this);
	frameScrollBar_->setObjectName(QStringLiteral("timelineFrameScrollBar"));
	frameScrollBar_->setRange(0, 0);
	frameScrollBar_->setEnabled(false);
	frameScrollBar_->setMinimumWidth(180);
	frameScrollBar_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	root->addWidget(frameScrollBar_);

	// 设置菜单：时间轴（帧 / 时间码）与帧率，各组单选。
	settingsMenu_ = new QMenu(this);
	settingsMenu_->setObjectName(QStringLiteral("timelineSettingsMenu"));
	const auto addChoice = [&](QActionGroup* group, const QString& objectName,
	                           std::function<void()> onTriggered) {
		QAction* action = settingsMenu_->addAction(QString());
		action->setObjectName(objectName);
		action->setCheckable(true);
		action->setActionGroup(group);
		connect(action, &QAction::triggered, this, [onTriggered] { onTriggered(); });
		return action;
	};
	timelineSectionAction_ = settingsMenu_->addAction(QString());
	timelineSectionAction_->setObjectName(QStringLiteral("timelineTimelineSectionAction"));
	timelineSectionAction_->setEnabled(false);
	auto* unitsGroup = new QActionGroup(this);
	timelineFramesAction_ = addChoice(unitsGroup, QStringLiteral("timelineUnitsFramesAction"),
	                                  [this] { setTimelineUnits(TimelineUnits::Frames); });
	timelineTimecodeAction_ = addChoice(unitsGroup, QStringLiteral("timelineUnitsTimecodeAction"),
	                                    [this] { setTimelineUnits(TimelineUnits::Timecode); });
	fpsGroup_ = new QActionGroup(this);
	rebuildFpsMenuSection();
}

/**
 * @brief 连接按钮、滚动条与定时器信号。
 */
void CarbonUITimeline::connectSignals() {
	connect(recordButton_, &QPushButton::clicked, this, &CarbonUITimeline::onRecordButtonClicked);
	connect(playButton_, &QPushButton::clicked, this, [this] { setPlaying(!isPlaying()); });
	connect(resetButton_, &QPushButton::clicked, this, &CarbonUITimeline::resetPlayback);
	connect(lastFrameButton_, &QPushButton::clicked, this, &CarbonUITimeline::goToLastFrame);
	connect(loopButton_, &QPushButton::toggled, this, &CarbonUITimeline::setLoopPlayback);
	connect(previousButton_, &QPushButton::clicked, this, &CarbonUITimeline::previousFrame);
	connect(nextButton_, &QPushButton::clicked, this, &CarbonUITimeline::nextFrame);
	connect(settingsButton_, &QPushButton::clicked, this, &CarbonUITimeline::showSettingsMenu);
	connect(frameScrollBar_, &QScrollBar::valueChanged, this,
	        &CarbonUITimeline::onFrameScrollBarValueChanged);
	// 拖动滚动条时自动暂停，避免定时器与用户操作抢帧号。
	connect(frameScrollBar_, &QScrollBar::sliderPressed, this, [this] { setPlaying(false); });
	connect(recordTimer_, &QTimer::timeout, this, &CarbonUITimeline::onRecordTick);
	connect(playbackTimer_, &QTimer::timeout, this, &CarbonUITimeline::onPlaybackTick);
}

/**
 * @brief 按当前状态刷新全部按钮/控件的使能与文字。
 */
void CarbonUITimeline::syncUiForState() {
	const bool playbackReady = state_ == State::Playing && playbackTotalFrames_ > 0;

	recordButton_->setToolTip(state_ == State::Recording ? labels_.stopRecord : labels_.record);
	recordButton_->setEnabled(state_ != State::Playing);
	// 帧率只在录制未开始时可选：录制中与播放态都锁定。
	for (QAction* action : fpsSectionActions_) {
		action->setEnabled(action != fpsSectionTitleAction_ && state_ == State::Recorded);
	}
	playButton_->setEnabled(playbackReady && playbackFps_ > 0.0);
	resetButton_->setEnabled(playbackReady);
	previousButton_->setEnabled(playbackReady && currentFrame_ > 1);
	nextButton_->setEnabled(playbackReady && currentFrame_ < playbackTotalFrames_);
	lastFrameButton_->setEnabled(playbackReady && currentFrame_ < playbackTotalFrames_);
	loopButton_->setEnabled(playbackReady);
	loopButton_->setChecked(loopPlayback_);
	frameScrollBar_->setEnabled(playbackReady);
	updateTransportIcons();
}

/**
 * @brief 刷新传输条图标：播放/暂停切换，禁用时图标变暗。
 */
void CarbonUITimeline::updateTransportIcons() {
	// 按钮本身只显示图标：iconSize 与图标逻辑尺寸一致，禁用时换成暗色。
	const auto apply = [](QPushButton* button, TransportIcon icon, bool accent) {
		const QColor& color = !button->isEnabled()
		                          ? kTransportDisabledColor
		                          : (accent ? kTransportAccentColor : kTransportIconColor);
		button->setIconSize(transportIconSize(icon));
		button->setIcon(makeTransportIcon(icon, color));
	};
	const TransportIcon playIcon = isPlaying() ? TransportIcon::Pause : TransportIcon::Play;
	apply(playButton_, playIcon, false);
	playButton_->setToolTip(isPlaying() ? labels_.pause : labels_.play);
	apply(resetButton_, TransportIcon::FirstFrame, false);
	apply(previousButton_, TransportIcon::PrevFrame, true);
	apply(nextButton_, TransportIcon::NextFrame, true);
	apply(lastFrameButton_, TransportIcon::LastFrame, false);
	apply(loopButton_, TransportIcon::Loop, false);
	apply(settingsButton_, TransportIcon::Settings, false);
	// 录制按钮：不可用时灰色圆圈，录制中红色方块，其余红色圆圈。
	const TransportIcon recordIcon =
	    state_ == State::Recording ? TransportIcon::StopRecord : TransportIcon::Record;
	recordButton_->setIconSize(transportIconSize(recordIcon));
	recordButton_->setIcon(makeTransportIcon(
	    recordIcon, recordButton_->isEnabled() ? kRecordColor : kTransportDisabledColor));
}

/**
 * @brief 设置帧刻度尺的标注单位（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::setTimelineUnits(TimelineUnits units) {
	if (timelineUnits_ == units) {
		return;
	}
	timelineUnits_ = units;
	auto* ruler = static_cast<TimelineRuler*>(frameScrollBar_);
	if (ruler != nullptr) {
		ruler->timecodeUnits = (timelineUnits_ == TimelineUnits::Timecode);
		ruler->update();
	}
	// 菜单勾选状态与当前单位保持一致。
	timelineFramesAction_->setChecked(timelineUnits_ == TimelineUnits::Frames);
	timelineTimecodeAction_->setChecked(timelineUnits_ == TimelineUnits::Timecode);
	Q_EMIT timelineUnitsChanged(timelineUnits_);
}

/**
 * @brief 查询帧刻度尺的标注单位（详见 CarbonUITimeline.h）。
 */
CarbonUITimeline::TimelineUnits CarbonUITimeline::timelineUnits() const {
	return timelineUnits_;
}

/**
 * @brief 刷新传输条左侧的时间框与帧号框（详见 CarbonUITimeline.h）。
 */
void CarbonUITimeline::refreshTimecode() {
	// 两个框等宽：以时间码 "0:00:00:00" 的文字宽度为准（加上 QSS 左右内边距），
	// 只允许更长的内容把帧号框撑宽。
	QFont timeFont = timecodeLabel_->font();
	timeFont.setPixelSize(13);
	timeFont.setBold(true);
	const int boxWidth =
	    QFontMetrics(timeFont).horizontalAdvance(QStringLiteral("0:00:00:00")) + 18;
	timecodeLabel_->setMinimumWidth(boxWidth);
	frameLabel_->setMinimumWidth(boxWidth);

	const bool playing = state_ == State::Playing;
	timecodeLabel_->setText(timecodeForFrameIndex(playing ? currentFrame_ - 1 : 0, rulerFps()));
	frameLabel_->setText(QStringLiteral("%1 / %2").arg(currentFrame_).arg(playbackTotalFrames_));
}

/**
 * @brief 返回刻度尺时间码换算使用的帧率（未载入文件时用默认帧率）。
 */
int CarbonUITimeline::rulerFps() const {
	return playbackFps_ > 0.0 ? qMax(1, qRound(playbackFps_)) : kPlaceholderFps;
}

/**
 * @brief 刷新设置菜单中各分组的标题与选项文字。
 */
void CarbonUITimeline::retranslateSettingsMenu() {
	timelineSectionAction_->setText(labels_.timelineSection);
	timelineFramesAction_->setText(labels_.timelineFrames);
	timelineTimecodeAction_->setText(labels_.timelineTimecode);
	if (fpsSectionTitleAction_ != nullptr) {
		fpsSectionTitleAction_->setText(labels_.frameRate);
	}
	// 菜单勾选状态与当前单位保持一致。
	timelineFramesAction_->setChecked(timelineUnits_ == TimelineUnits::Frames);
	timelineTimecodeAction_->setChecked(timelineUnits_ == TimelineUnits::Timecode);
}

/**
 * @brief 在齿轮按钮正下方弹出设置菜单。
 */
void CarbonUITimeline::showSettingsMenu() {
	settingsMenu_->popup(settingsButton_->mapToGlobal(QPoint(0, settingsButton_->height() + 4)));
}

/**
 * @brief 刷新当前帧索引标签并同步按钮使能。
 */
void CarbonUITimeline::refreshFrameUi() {
	refreshTimecode();
	syncUiForState();
}

/**
 * @brief 开始录制：重置计数、启动计时并发出 recordingStarted()。
 */
void CarbonUITimeline::startRecording() {
	frozenElapsedMs_ = 0;
	frozenFrames_ = 0;
	recordStartMs_ = QDateTime::currentMSecsSinceEpoch();
	recordingActive_ = true;
	recordTimer_->start(kRecordTickIntervalMs);
	setState(State::Recording);
	emit recordingStarted(recordFps_);
}

/**
 * @brief 停止录制：冻结计数、停止计时并发出 recordingStopped()。
 */
void CarbonUITimeline::stopRecording() {
	if (!recordingActive_) {
		return;
	}
	const qint64 elapsed = qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - recordStartMs_);
	recordingActive_ = false;
	recordTimer_->stop();
	frozenElapsedMs_ = elapsed;
	frozenFrames_ = static_cast<int>(qMin(kMaxDisplayFrames, elapsed * recordFps_ / 1000));
	setState(State::Recorded);
	emit recordingStopped(frozenElapsedMs_, frozenFrames_);
}

/**
 * @brief 切换状态：刷新 UI 并发出 stateChanged()。
 */
void CarbonUITimeline::setState(State state) {
	if (state_ == state) {
		return;
	}
	state_ = state;
	syncUiForState();
	emit stateChanged(state_);
}
