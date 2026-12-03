const config = require('../../config')
const {
  FEEDER_PROPERTIES, WEIGHT_PROPERTY, readFeederProperties, reportTimestamp,
  summarizeWeightHistory, formatFeederAnalysis
} = require('../../utils/feeder-properties')

const POLLING_INTERVAL_MS = 5000
const ANALYSIS_TIMEOUT_MS = 60000
const FEED_TIMEOUT_MS = 18000
const WEIGHT_HISTORY_WINDOW_MS = 24 * 60 * 60 * 1000
const WEIGHT_HISTORY_REFRESH_MS = 60000
const DEVICE_STATUS_TEXT = {
  '0': '设备离线',
  '1': '设备在线',
  '2': '设备未激活'
}

Page({
  data: {
    activeTab: 'data',
    legacyFoodTrend: '',
    dailyEatingCount: '--',
    lastEatingTime: '--:--',
    feederData: readFeederProperties([]),
    headerInset: 0,
    lastFeedLabel: '暂无回执',
    feedPending: false,
    feedStatus: '联调模式，仅记录指令',
    scheduleDraft: null,
    schedulePending: false,
    scheduleStatus: '',
    lastAnalysisTime: '',
    weightTrend: { bars: [], delta: '', error: false },
    aiAnalysis: '正在读取最新分析结果…',
    analysisReport: null,
    analysisDetailsOpen: false,
    isAnalyzing: false,
    cloudConnected: false,
    cloudStatus: '正在读取 OneNET',
    cloudRefreshing: false,
    deviceStatus: 'unknown',
    deviceStatusText: '查询设备状态',
    statusText: '正在连接',
    lastUpdated: '--:--'
  },

  onLoad() {
    const capsule = wx.getMenuButtonBoundingClientRect?.()
    if (capsule?.bottom > 0) this.setData({ headerInset: Math.ceil(capsule.bottom) })
    this.analysisBaseline = ''
    this.commandAcknowledged = false
    this.refreshDashboard()
    this.pollingTimer = setInterval(
      () => this.refreshDashboard(),
      POLLING_INTERVAL_MS
    )
  },

  onUnload() {
    this.unloaded = true
    if (this.pollingTimer) clearInterval(this.pollingTimer)
    if (this.analysisTimeout) clearTimeout(this.analysisTimeout)
    if (this.feedTimeout) clearTimeout(this.feedTimeout)
  },

  formatTime(date) {
    const hours = date.getHours().toString().padStart(2, '0')
    const minutes = date.getMinutes().toString().padStart(2, '0')
    return hours + ':' + minutes
  },

  switchTab(event) {
    const tab = event.currentTarget.dataset.tab
    if (tab !== 'data' && tab !== 'ai') return
    this.setData({ activeTab: tab })
    if (tab === 'ai') this.fetchWeightHistory()
  },

  toggleAnalysisDetails() {
    this.setData({ analysisDetailsOpen: !this.data.analysisDetailsOpen })
  },

  findProperty(properties, identifier) {
    return properties.find(item => item?.identifier === identifier)
  },

  isCommandActive(value) {
    return value === true || value === 1 ||
      value === '1' || value === 'true'
  },

  finishAnalysis(update) {
    if (this.analysisTimeout) {
      clearTimeout(this.analysisTimeout)
      this.analysisTimeout = null
    }
    update.isAnalyzing = false
    update.statusText = '分析完成'
    this.commandAcknowledged = false
  },

  refreshDashboard(event) {
    this.fetchDeviceStatus()
    this.fetchCloudData(event)
  },

  deviceQuery() {
    return 'product_id=' + encodeURIComponent(config.onenet.productId) +
      '&device_name=' + encodeURIComponent(config.onenet.deviceName)
  },

  fetchWeightHistory() {
    if (this.unloaded || this.weightHistoryPending || !this.data.feederData.hasWeight) return
    const now = Date.now()
    if (this.lastWeightQuery && now - this.lastWeightQuery < WEIGHT_HISTORY_REFRESH_MS) return
    this.lastWeightQuery = now
    this.weightHistoryPending = true
    const start = now - WEIGHT_HISTORY_WINDOW_MS
    const showError = () => {
      if (!this.unloaded) this.setData({ weightTrend: { bars: [], delta: '', error: true } })
    }
    wx.request({
      url: config.onenet.apiBaseUrl + '/thingmodel/query-device-property-history?' +
        this.deviceQuery() + '&identifier=' + WEIGHT_PROPERTY +
        '&limit=100&start_time=' + start + '&end_time=' + now,
      method: 'GET',
      header: { Authorization: config.onenet.authorization },
      timeout: 8000,
      success: res => {
        if (this.unloaded) return
        const list = res.data?.data?.list
        if (res.statusCode !== 200 || res.data?.code !== 0 || !Array.isArray(list)) {
          showError()
          return
        }
        this.setData({ weightTrend: summarizeWeightHistory(list, start, now) })
      },
      fail: showError,
      complete: () => { this.weightHistoryPending = false }
    })
  },

  fetchDeviceStatus() {
    if (this.statusRequestPending) return
    this.statusRequestPending = true
    const showStatus = value => {
      if (this.unloaded) return
      const status = typeof value === 'number' || typeof value === 'string'
        ? String(value)
        : 'unknown'
      const label = Object.prototype.hasOwnProperty.call(DEVICE_STATUS_TEXT, status)
        ? DEVICE_STATUS_TEXT[status]
        : null
      this.setData({
        deviceStatus: label ? status : 'unknown',
        deviceStatusText: label || '状态未知'
      })
    }

    wx.request({
      url: config.onenet.apiBaseUrl + '/device/detail?' + this.deviceQuery(),
      method: 'GET',
      header: { Authorization: config.onenet.authorization },
      timeout: 8000,
      success: res => {
        const value = res.statusCode === 200 && res.data?.code === 0
          ? res.data.data?.status : undefined
        showStatus(value)
      },
      fail: () => showStatus(undefined),
      complete: () => { this.statusRequestPending = false }
    })
  },

  fetchCloudData(event) {
    if (this.cloudRequestPending) return
    this.cloudRequestPending = true
    if (event?.type === 'tap') this.setData({ cloudRefreshing: true })
    const url = config.onenet.apiBaseUrl +
      '/thingmodel/query-device-property?' + this.deviceQuery()

    wx.request({
      url,
      method: 'GET',
      header: {
        Authorization: config.onenet.authorization
      },
      timeout: 8000,
      success: res => {
        if (this.unloaded) return
        if (res.statusCode !== 200 || !res.data || res.data.code !== 0 ||
            !Array.isArray(res.data.data)) {
          this.setData({
            cloudConnected: false,
            cloudStatus: '读取失败',
            statusText: '数据连接异常'
          })
          return
        }

        const properties = res.data.data
        const replyProperty = this.findProperty(properties, 'ai_reply')
        const commandProperty = this.findProperty(properties, 'ai_cmd')
        const propertyIds = config.onenet.properties
        const legacyFoodTrend = this.findProperty(
          properties,
          propertyIds.foodTrend
        )?.value
        const dailyCountProperty = this.findProperty(
          properties,
          propertyIds.dailyEatingCount
        )
        const lastEatingProperty = this.findProperty(
          properties,
          propertyIds.lastEatingTime
        )
        const reply = typeof replyProperty?.value === 'string' ? replyProperty.value : ''
        const reportedAt = reportTimestamp(replyProperty?.time)
        const commandActive = this.isCommandActive(commandProperty?.value)
        const feederData = readFeederProperties(properties)
        if (this.pendingFeedId && feederData.feedReceipt?.id === this.pendingFeedId) {
          this.finishFeed(feederData.result)
        }
        const update = {
          cloudConnected: true,
          cloudStatus: '云端已同步',
          feederData,
          legacyFoodTrend: legacyFoodTrend == null ? '' : String(legacyFoodTrend),
          lastFeedLabel: feederData.resultAt
            ? this.formatTime(new Date(feederData.resultAt)) + ' · ' + feederData.result
            : feederData.result,
          lastUpdated: this.formatTime(new Date())
        }

        const hasDailyCount = dailyCountProperty?.value !== undefined
        const hasLastEating = lastEatingProperty?.value !== undefined

        if (hasDailyCount) {
          update.dailyEatingCount = String(dailyCountProperty.value)
        }
        if (hasLastEating) {
          update.lastEatingTime = String(lastEatingProperty.value)
        }
        if (reply) {
          if (reply !== this.data.aiAnalysis) {
            update.aiAnalysis = reply
            update.analysisReport = formatFeederAnalysis(reply)
            update.analysisDetailsOpen = false
          }
          if (reportedAt && !commandActive && reply !== '分析中...' && !reply.includes('等待 AI 指令')) {
            this.latestAnalysisAt = reportedAt
            update.lastAnalysisTime = this.formatTime(new Date(reportedAt))
          }
        }

        if (this.data.isAnalyzing) {
          const processing = commandActive || reply === '分析中...'
          if (processing) {
            this.commandAcknowledged = true
            update.statusText = '分析处理中'
          } else if (reply && (
            this.commandAcknowledged ||
            reply !== this.analysisBaseline ||
            (this.analysisBaselineAt && reportedAt > this.analysisBaselineAt)
          )) {
            this.finishAnalysis(update)
          }
        } else if (['正在连接', '数据连接异常', '无法连接 OneNET']
          .includes(this.data.statusText)) {
          update.statusText = '云端已同步'
        }

        this.setData(update)
        if (this.data.activeTab === 'ai') this.fetchWeightHistory()
      },
      fail: () => {
        if (this.unloaded) return
        this.setData({
          cloudConnected: false,
          cloudStatus: '无法连接 OneNET',
          statusText: '无法连接 OneNET'
        })
      },
      complete: () => {
        this.cloudRequestPending = false
        if (!this.unloaded && this.data.cloudRefreshing) {
          this.setData({ cloudRefreshing: false })
        }
      }
    })
  },

  setDeviceProperties(params) {
    return new Promise((resolve, reject) => {
      wx.request({
        url: config.onenet.apiBaseUrl + '/thingmodel/set-device-property',
        method: 'POST',
        header: {
          Authorization: config.onenet.authorization,
          'Content-Type': 'application/json'
        },
        timeout: 10000,
        data: {
          product_id: config.onenet.productId,
          device_name: config.onenet.deviceName,
          params
        },
        success: res => resolve(res.statusCode === 200 && res.data?.code === 0
          ? res.data.data : null),
        fail: reject
      })
    })
  },

  updateSchedule(event) {
    const field = event.currentTarget.dataset.field
    const { feederData, scheduleDraft, schedulePending } = this.data
    if (schedulePending || (field !== 'time' && field !== 'enabled')) return
    const confirmed = {
      time: feederData.time === '—' ? '08:00' : feederData.time,
      enabled: feederData.timerEnabled === true
    }
    this.setData({
      scheduleDraft: { ...(scheduleDraft || confirmed), [field]: event.detail.value },
      scheduleStatus: ''
    })
  },

  async saveSchedule() {
    const { deviceStatus, feederData, schedulePending, scheduleDraft } = this.data
    if (deviceStatus !== '1' || !feederData.hasScheduleProperties || schedulePending || !scheduleDraft) return
    this.setData({ schedulePending: true, scheduleStatus: '等待设备确认…' })
    let saved = false
    try {
      const receipt = await this.setDeviceProperties({
        [FEEDER_PROPERTIES.time]: scheduleDraft.time,
        [FEEDER_PROPERTIES.timer]: scheduleDraft.enabled
      })
      saved = receipt?.code === 200 && receipt.msg === 'schedule saved'
    } catch {
      // A lost response leaves the device state unconfirmed until the next refresh.
    }
    if (this.unloaded) return
    this.setData({
      schedulePending: false,
      scheduleDraft: saved ? null : scheduleDraft,
      scheduleStatus: saved ? '设备已保存计划' : '未确认保存，请刷新后检查',
      ...(saved ? {
        'feederData.time': scheduleDraft.time,
        'feederData.timerEnabled': scheduleDraft.enabled,
        'feederData.timer': scheduleDraft.enabled ? '已开启' : '已关闭'
      } : {})
    })
    this.fetchCloudData()
  },

  finishFeed(status) {
    clearTimeout(this.feedTimeout)
    this.feedTimeout = null
    this.pendingFeedId = null
    this.setData({ feedPending: false, feedStatus: status })
  },

  async feedNow() {
    if (this.pendingFeedId || this.data.deviceStatus !== '1' || !this.data.feederData.hasFeedProperties) return
    const id = `feed-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 10)}`
    this.pendingFeedId = id
    this.setData({ feedPending: true, feedStatus: '等待设备确认…' })
    this.feedTimeout = setTimeout(() => this.finishFeed('未收到设备回执，请查看串口'), FEED_TIMEOUT_MS)
    try {
      const receipt = await this.setDeviceProperties({ [FEEDER_PROPERTIES.feed]: id })
      if (this.unloaded || this.pendingFeedId !== id) return
      if (receipt?.code === 200 && receipt.msg === 'feed command logged') {
        this.finishFeed('设备已记录指令，请查看串口')
      } else if (receipt?.code >= 400) {
        this.finishFeed('设备拒绝指令')
      }
      this.fetchCloudData()
    } catch {
      // Polling can still pick up the matching receipt after an HTTP timeout.
    }
  },

  analyzeWithDeepSeek() {
    if (this.data.isAnalyzing) return

    this.analysisBaseline = this.data.aiAnalysis
    this.analysisBaselineAt = this.latestAnalysisAt
    this.commandAcknowledged = false
    this.setData({
      isAnalyzing: true,
      statusText: '正在发送指令'
    })

    this.analysisTimeout = setTimeout(() => {
      this.analysisTimeout = null
      this.setData({
        isAnalyzing: false,
        statusText: '分析请求超时'
      })
    }, ANALYSIS_TIMEOUT_MS)

    wx.request({
      url: config.onenet.apiBaseUrl +
        '/thingmodel/set-device-property',
      method: 'POST',
      header: {
        Authorization: config.onenet.authorization,
        'Content-Type': 'application/json'
      },
      data: {
        product_id: config.onenet.productId,
        device_name: config.onenet.deviceName,
        params: {
          ai_cmd: true
        }
      },
      success: res => {
        if (res.data && res.data.code === 0) {
          this.setData({ statusText: '等待 AI 返回' })
          return
        }

        if (this.analysisTimeout) clearTimeout(this.analysisTimeout)
        this.analysisTimeout = null
        this.setData({
          isAnalyzing: false,
          statusText: '指令发送失败'
        })
      },
      fail: () => {
        if (this.analysisTimeout) clearTimeout(this.analysisTimeout)
        this.analysisTimeout = null
        this.setData({
          isAnalyzing: false,
          statusText: '无法连接 OneNET'
        })
      }
    })
  }
})
