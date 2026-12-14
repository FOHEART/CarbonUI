/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/**
 * @file  CarbonUITimeline.h
 * @brief 时间轴控件：三态互斥的 MotionBuilder 风格紧凑传输条，带设置菜单。
 * @author CarbonUI
 * @date  2026-12-14
 * @version 见 include/CarbonUIVersion.h（工程版本唯一来源）
 * @ingroup carbonui
 *
 * @details
 * 控件自身只管理"状态 + 帧号"，帧内容由宿主程序的外部控件负责显示：
 * - 录制态：录制按钮图标由红色圆圈变为红色方块，按选定帧率累计时长与总帧数，可通过
 *   recordingElapsedMs() / recordingFrames() 查询；
 * - 录制结束态：再次点击录制按钮进入，时长与帧数冻结在最后一帧；初始态也
 *   归入本态（帧数 0、时长 0），此时点击录制按钮开始一段新录制；
 * - 播放态：由 @ref CarbonUITimeline::loadPlayback 导入外部文件的总帧数与帧率后进入，
 *   水平滚动条可拖动定位帧号，播放 / 暂停 / 重置 / 上一帧 / 下一帧按钮受控使能。
 *
 * 三种状态互斥，任何切换都发出 @ref CarbonUITimeline::stateChanged "stateChanged"；帧号变化
 * （拖动、逐帧、自动播放）统一发 @ref CarbonUITimeline::frameChanged "frameChanged"，
 * 宿主据此更新外部帧显示控件。
 *
 * 外观是固定 108px 高的两行传输条：上行为录制按钮 | 传输条（时间码框、当前帧/总帧数
 * 框、播放控制、循环、设置），下行为整宽的 MotionBuilder 风格帧刻度尺。刻度尺上部
 * 是帧号与刻度，下部黑框内是蓝色播放头，红色当前帧三角+标签指向该黑框，横向随
 * 宿主宽度伸展，适合直接嵌入 3D 软件窗口底部使用。
 *
 * 设置（齿轮）按钮弹出设置菜单，包含：时间轴单位（帧 / 时间码）与录制帧率；帧率
 * 只在录制未开始时可选。
 *
 * 线程约定：与所有 QWidget 一样，只允许在 GUI 主线程使用。
 */

#ifndef CARBONUITIMELINE_H
#define CARBONUITIMELINE_H

#include "carbonui_global.h"

#include <QtCore/QString>
#include <QtCore/QVector>
#include <QtWidgets/QWidget>

class QAction;
class QActionGroup;
class QLabel;
class QMenu;
class QPushButton;
class QScrollBar;
class QTimer;

/**
 * @brief 时间轴控件按钮与说明文字集合（宿主可注入本地化文案）。
 *
 * @details 默认值是中文；宿主程序在语言切换时调用
 *          CarbonUITimeline::setLabels() 整组替换，避免库内耦合翻译系统。
 */
struct CARBONUI_DLL_API CarbonUITimelineLabels {
	QString record = QStringLiteral("录制");             ///< 开始录制按钮的提示文字。
	QString stopRecord = QStringLiteral("停止录制");     ///< 录制中按钮的提示文字。
	QString play = QStringLiteral("播放");               ///< 播放按钮文字。
	QString pause = QStringLiteral("暂停");              ///< 暂停按钮文字。
	QString reset = QStringLiteral("重置");              ///< 回到第一帧按钮文字。
	QString nextFrame = QStringLiteral("下一帧");        ///< 下一帧按钮文字。
	QString previousFrame = QStringLiteral("上一帧");    ///< 上一帧按钮文字。
	QString lastFrame = QStringLiteral("最后一帧");      ///< 快进到最后一帧按钮文字。
	QString loop = QStringLiteral("循环播放");           ///< 循环播放开关文字。
	QString timecode = QStringLiteral("时间");           ///< 传输条左侧时间码提示文字。
	QString settings = QStringLiteral("时间轴设置");     ///< 设置（齿轮）按钮提示文字。
	QString timelineSection = QStringLiteral("时间轴");  ///< 设置菜单「时间轴」分组标题。
	QString frameIndex = QStringLiteral("帧号");         ///< 「当前帧/总帧数」框的提示文字。
	QString timelineFrames = QStringLiteral("帧");       ///< 时间轴：按帧号标注刻度。
	QString timelineTimecode = QStringLiteral("时间码"); ///< 时间轴：按时间码标注刻度。
	QString frameRate = QStringLiteral("帧率");          ///< 设置菜单「帧率」分组标题。
};

/**
 * @brief CarbonUI 时间轴控件：自带暗色 QSS 的 QWidget 子类。
 */
class CARBONUI_DLL_API CarbonUITimeline : public QWidget {
	Q_OBJECT

  public:
	/**
	 * @brief 三种互斥工作状态。
	 *
	 * @details 初始值为 ::State::Recorded（无录制数据的形态），因此对外只有
	 *          三种状态；在此态点击录制按钮即开始新录制。
	 */
	enum class State : quint8 {
		Recording, ///< 录制中：计数递增，录制按钮图标为红色方块。
		Recorded,  ///< 录制结束：时长与帧数冻结在最后一帧（含初始空数据形态）。
		Playing    ///< 播放：已导入外部文件，按文件帧率播放并管理当前帧号。
	};
	Q_ENUM(State)

	/**
	 * @brief 帧刻度尺的标注单位（由设置菜单「时间轴」切换）。
	 */
	enum class TimelineUnits : quint8 {
		Frames,   ///< 按帧号标注刻度（默认）。
		Timecode, ///< 按时间码标注刻度。
	};
	Q_ENUM(TimelineUnits)

	/**
	 * @brief 构造时间轴控件并完成外观、子控件与定时器装配。
	 * @param[in] parent 父控件指针，**可为 NULL**。
	 */
	explicit CarbonUITimeline(QWidget* parent = nullptr);

	/**
	 * @brief 查询当前状态（三种互斥状态之一）。
	 * @return 当前状态枚举值。
	 */
	State state() const;

	/**
	 * @brief 查询可选录制帧率列表。
	 * @return 当前帧率数组（默认 30、60；可在数组中继续追加其它帧率）。
	 */
	QVector<int> supportedFrameRates() const;

	/**
	 * @brief 整组替换可选录制帧率并刷新设置菜单的「帧率」分组。
	 * @param[in] rates 新帧率列表；非正数项被忽略，空列表回退为 30 fps。
	 *                  当前选中值若仍存在则保留，否则选中第一项。
	 */
	void setRecordingFrameRates(const QVector<int>& rates);

	/**
	 * @brief 选择录制帧率；不在列表中的值会被追加进可选列表。
	 * @param[in] fps 目标帧率，必须大于 0；非正数被忽略。
	 */
	void setRecordingFrameRate(int fps);

	/**
	 * @brief 查询当前录制帧率。
	 * @return 帧率（帧/秒），恒大于 0。
	 */
	int recordingFrameRate() const;

	/**
	 * @brief 查询录制时长（录制中实时值、录制结束后冻结值）。
	 * @return 毫秒数。
	 */
	qint64 recordingElapsedMs() const;

	/**
	 * @brief 查询录制总帧数（录制中实时值、录制结束后冻结值）。
	 * @return 帧数。
	 */
	int recordingFrames() const;

	/**
	 * @brief 导入外部文件的播放参数并进入播放态。
	 * @param[in] totalFrames 文件数据总帧数，必须大于 0。
	 * @param[in] frameRate   文件规定的播放帧率，必须大于 0。
	 * @param[in] fileName    文件路径或标识，仅作展示/查询用，可为空。
	 * @return 导入成功返回 true；参数非法时清空播放数据并返回 false。
	 */
	bool loadPlayback(int totalFrames, double frameRate, const QString& fileName = QString());

	/**
	 * @brief 清空播放数据并退回录制结束态。
	 */
	void clearPlayback();

	/**
	 * @brief 查询当前文件总帧数。
	 * @return 总帧数；未导入文件时为 0。
	 */
	int totalFrames() const;

	/**
	 * @brief 查询文件规定的播放帧率。
	 * @return 帧率（帧/秒）；未导入文件时为 0。
	 */
	double playbackFrameRate() const;

	/**
	 * @brief 查询当前帧号。
	 * @return 1 基帧号；未导入文件时为 0。
	 */
	int currentFrame() const;

	/**
	 * @brief 查询已导入文件的路径或标识。
	 * @return 导入时传入的字符串。
	 */
	QString playbackFileName() const;

	/**
	 * @brief 定位到指定帧（1 基），越界值被裁剪到 [1, 总帧数]。
	 * @param[in] frame 目标帧号。
	 */
	void setCurrentFrame(int frame);

	/**
	 * @brief 暂停播放并回到当前文件的第一帧。
	 */
	void resetPlayback();

	/**
	 * @brief 暂停播放并回到当前文件的最后一帧。
	 */
	void goToLastFrame();

	/**
	 * @brief 前进一帧（到末帧后不再前进）。
	 */
	void nextFrame();

	/**
	 * @brief 后退一帧（到首帧后不再后退）。
	 */
	void previousFrame();

	/**
	 * @brief 开始或暂停按文件帧率自动播放。
	 * @param[in] playing true 为播放，false 为暂停；非播放态或参数无效时忽略。
	 */
	void setPlaying(bool playing);

	/**
	 * @brief 查询自动播放定时器是否正在运行。
	 * @return 正在播放返回 true。
	 */
	bool isPlaying() const;

	/**
	 * @brief 开关循环播放：开启后自动播放到末帧时回到第一帧继续，不再发出
	 *        playbackFinished()。
	 * @param[in] loop true 为循环播放。
	 */
	void setLoopPlayback(bool loop);

	/**
	 * @brief 查询是否循环播放。
	 * @return 循环播放返回 true。
	 */
	bool isLoopPlayback() const;

	/**
	 * @brief 设置帧刻度尺的标注单位。
	 * @param[in] units 标注单位。
	 */
	void setTimelineUnits(TimelineUnits units);

	/**
	 * @brief 查询帧刻度尺的标注单位。
	 * @return 标注单位，默认为 ::TimelineUnits::Frames。
	 */
	TimelineUnits timelineUnits() const;

	/**
	 * @brief 整组替换按钮与说明文字（用于宿主语言切换）。
	 * @param[in] labels 新文案集合。
	 */
	void setLabels(const CarbonUITimelineLabels& labels);

  signals:
	/**
	 * @brief 三态之一发生变化。
	 * @param[in] state 切换后的状态。
	 */
	void stateChanged(CarbonUITimeline::State state);

	/**
	 * @brief 开始录制（点击录制按钮进入录制态时发出）。
	 * @param[in] frameRate 本次录制使用的帧率。
	 */
	void recordingStarted(int frameRate);

	/**
	 * @brief 录制结束（再次点击录制按钮时发出）。
	 * @param[in] elapsedMs  冻结的录制时长（毫秒）。
	 * @param[in] totalFrames 冻结的录制总帧数（停在最后一帧）。
	 */
	void recordingStopped(qint64 elapsedMs, int totalFrames);

	/**
	 * @brief 当前帧号变化（载入/清空文件、拖动滚动条、逐帧或自动播放均会发出）。
	 * @param[in] frame 新的 1 基帧号；0 表示播放数据已清空，帧内容由宿主外部控件显示。
	 */
	void frameChanged(int frame);

	/**
	 * @brief 自动播放到最后一帧后停止。
	 */
	void playbackFinished();

	/**
	 * @brief 帧刻度尺的标注单位变化。
	 * @param[in] units 新的标注单位。
	 */
	void timelineUnitsChanged(TimelineUnits units);

  private slots:
	/// @brief 录制按钮点击：录制态 -> 录制结束态，其它态 -> 开始录制。
	void onRecordButtonClicked();

	/// @brief 录制计时刷新：累计时长与帧数并缓存冻结值。
	void onRecordTick();

	/// @brief 自动播放定时器到点：前进一帧或到末帧后停止。
	void onPlaybackTick();

	/**
	 * @brief 水平滚动条取值变化：同步当前帧号并上报。
	 * @param[in] value 滚动条 0 基取值，帧号 = value + 1。
	 */
	void onFrameScrollBarValueChanged(int value);

  private:
	/// @brief 装配子控件、布局与样式（仅构造时调用一次）。
	void buildUi();

	/// @brief 连接按钮、滚动条与定时器信号（仅构造时调用一次）。
	void connectSignals();

	/// @brief 按当前状态刷新全部按钮/控件的使能与文字。
	void syncUiForState();

	/// @brief 刷新当前帧索引标签并同步按钮使能。
	void refreshFrameUi();

	/// @brief 刷新传输条左侧的时间框（时:分:秒:帧）与帧号框（当前帧/总帧数）。
	void refreshTimecode();

	/// @brief 按当前状态刷新传输条图标（播放/暂停、使能/禁用、循环开关）。
	void updateTransportIcons();

	/**
	 * @brief 返回刻度尺时间码换算使用的帧率（未载入文件时用默认帧率）。
	 * @return 当前刻度尺换算使用的帧率（fps）。
	 */
	int rulerFps() const;

	/// @brief 刷新设置菜单中各分组的标题与选项文字（文案变化时调用）。
	void retranslateSettingsMenu();

	/// @brief 在齿轮按钮下方弹出设置菜单。
	void showSettingsMenu();

	/// @brief 按可选帧率列表重建设置菜单的「帧率」分组，并勾选当前帧率。
	///      仅在可选列表变化时调用；只切换当前帧率时用 syncFpsMenuChecks()。
	void rebuildFpsMenuSection();

	/// @brief 让设置菜单「帧率」分组的勾选与当前帧率一致（不重建菜单项）。
	void syncFpsMenuChecks();

	/// @brief 开始录制：重置计数、启动计时并发出 recordingStarted()。
	void startRecording();

	/// @brief 停止录制：冻结计数、停止计时并发出 recordingStopped()。
	void stopRecording();

	/**
	 * @brief 切换状态：刷新 UI 并发出 stateChanged()。
	 * @param[in] state 新状态。
	 */
	void setState(State state);

	State state_ = State::Recorded; ///< 当前三态之一（初始为录制结束态的空形态）。
	CarbonUITimelineLabels labels_; ///< 当前按钮/说明文案。
	QVector<int> frameRates_;       ///< 可选录制帧率数组。
	int recordFps_ = 30;            ///< 当前录制帧率。
	qint64 frozenElapsedMs_ = 0;    ///< 录制时长（实时值/冻结值）。
	int frozenFrames_ = 0;          ///< 录制帧数（实时值/冻结值）。

	int playbackTotalFrames_ = 0; ///< 当前文件总帧数。
	double playbackFps_ = 0.0;    ///< 当前文件播放帧率。
	int currentFrame_ = 0;        ///< 当前 1 基帧号。
	QString playbackFileName_;    ///< 当前文件路径或标识。

	QTimer* recordTimer_ = nullptr;   ///< 录制时长/帧数刷新定时器。
	QTimer* playbackTimer_ = nullptr; ///< 自动播放定时器。
	qint64 recordStartMs_ = 0;        ///< 本段录制起点（QDateTime::currentMSecsSinceEpoch 基准）。
	bool recordingActive_ = false;    ///< 录制计时是否在运行。
	bool loopPlayback_ = false;       ///< 自动播放到末帧后是否回到第一帧继续。
	TimelineUnits timelineUnits_ = TimelineUnits::Frames; ///< 帧刻度尺标注单位。

	QActionGroup* fpsGroup_ = nullptr;          ///< 设置菜单里帧率选项的单选组。
	QAction* fpsSectionTitleAction_ = nullptr;  ///< 设置菜单「帧率」分组标题。
	QList<QAction*> fpsSectionActions_;         ///< 设置菜单帧率分组（分隔线、标题、各帧率项）。
	QPushButton* recordButton_ = nullptr;       ///< 录制/停止录制按钮。
	QPushButton* playButton_ = nullptr;         ///< 播放/暂停按钮。
	QPushButton* resetButton_ = nullptr;        ///< 重置到第一帧按钮。
	QPushButton* previousButton_ = nullptr;     ///< 上一帧按钮。
	QPushButton* nextButton_ = nullptr;         ///< 下一帧按钮。
	QPushButton* lastFrameButton_ = nullptr;    ///< 快进到最后一帧按钮。
	QPushButton* loopButton_ = nullptr;         ///< 循环播放开关（可选中按钮）。
	QPushButton* settingsButton_ = nullptr;     ///< 设置（齿轮）按钮。
	QMenu* settingsMenu_ = nullptr;             ///< 设置菜单。
	QAction* timelineFramesAction_ = nullptr;   ///< 菜单：时间轴「帧」。
	QAction* timelineTimecodeAction_ = nullptr; ///< 菜单：时间轴「时间码」。
	QAction* timelineSectionAction_ = nullptr;  ///< 菜单：「时间轴」分组标题。
	QLabel* timecodeLabel_ = nullptr;           ///< 传输条左侧的当前帧时间码框。
	QLabel* frameLabel_ = nullptr;              ///< 时间框右侧的「当前帧/总帧数」框。
	QScrollBar* frameScrollBar_ = nullptr;      ///< 帧号水平滚动条。
};

#endif // CARBONUITIMELINE_H
