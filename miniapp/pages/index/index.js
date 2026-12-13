const config = require('../../config')
const {
  FEEDER_PROPERTIES, WEIGHT_PROPERTY, readFeederProperties, readFeedHistory, reportTimestamp,
  readDailyAnalysis, summarizeFeedHistory, summarizeWeightHistory, readRecentWeightGrams
} = require('../../utils/feeder-properties')

const POLLING_INTERVAL_MS = 5000
const ANALYSIS_TIMEOUT_MS = 75000
const FEED_TIMEOUT_MS = 18000
const FEED_HISTORY_REFRESH_MS = 30000
const FEED_HISTORY_DISPLAY_LIMIT = 20
const FEED_HISTORY_PAGE_SIZE = 100
const WEIGHT_HISTORY_ENABLED = false
const WEIGHT_HISTORY_WINDOW_MS = 24 * 60 * 60 * 1000
const WEIGHT_HISTORY_REFRESH_MS = 60000
const DEVICE_STATUS_TEXT = {
  '0': '设备离线',
  '1': '设备在线',
  '2': '设备未激活'
}

function localDate(date = new Date()) {
  const month = String(date.getMonth() + 1).padStart(2, '0')
  const day = String(date.getDate()).padStart(2, '0')
  return `${date.getFullYear()}-${month}-${day}`
}

Page({
  data: {
    activeTab: 'data',
    weightHistoryEnabled: WEIGHT_HISTORY_ENABLED,
    legacyFoodTrend: '',
    lastEatingTime: '--:--',
    feederData: readFeederProperties([]),
    headerInset: 0,
    lastFeedLabel: '暂无回执',
    feedPending: false,
    feedStatus: '等待出粮指令',
    feedHistory: [],
    feedHistoryLoading: false,
    feedHistoryError: false,
    dailyFeedSummary: null,
    scheduleDraft: null,
    schedulePending: false,
    scheduleStatus: '',
    lastAnalysisTime: '',
    weightTrend: { bars: [], delta: '', error: false },
    aiAnalysis: '',
    analysisStatus: '',
    isAnalyzing: false,
    cloudConnected: false,
    cloudStatus: '正在读取 OneNET',
    cloudRefreshing: false,
    deviceStatus: 'unknown',
    deviceStatusText: '查询设备状态',
    lastUpdated: '--:--'
  },

  onLoad() {
    const capsule = wx.getMenuButtonBoundingClientRect?.()
    if (capsule?.bottom > 0) this.setData({ headerInset: Math.ceil(capsule.bottom) })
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
    if (tab === 'ai') {
      this.fetchWeightHistory()
      this.fetchFeedHistory()
    }
  },

  findProperty(properties, identifier) {
    return properties.find(item => item?.identifier === identifier)
  },

  finishAnalysis(update, status) {
    if (this.analysisTimeout) {
      clearTimeout(this.analysisTimeout)
      this.analysisTimeout = null
    }
    update.isAnalyzing = false
    update.analysisStatus = status
    this.pendingAnalysisId = null
  },

  refreshDashboard(event) {
    this.fetchDeviceStatus()
    this.fetchCloudData(event)
  },

  deviceQuery() {
    return 'product_id=' + encodeURIComponent(config.onenet.productId) +
      '&device_name=' + encodeURIComponent(config.onenet.deviceName)
  },

  updateFeedHistory() {
    const now = new Date()
    const start = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime()
    const records = readFeedHistory(
      [...(this.cloudFeedHistory || []), this.latestFeedProperty], start, now.getTime()
    )
    const summary = this.completeFeedHistoryDay === start
      ? summarizeFeedHistory(records) : null
    if (summary) summary.date = localDate(now)
    if (summary?.latest) {
      summary.latest = {
        ...summary.latest,
        displayTime: this.formatTime(new Date(summary.latest.time))
      }
    }
    this.setData({
      dailyFeedSummary: summary,
      feedHistory: records.slice(0, FEED_HISTORY_DISPLAY_LIMIT).map(record => ({
        ...record,
        displayTime: this.formatTime(new Date(record.time))
      }))
    })
  },

  fetchFeedHistory(pendingId) {
    if (this.unloaded || this.data.feedHistoryLoading) return
    const now = new Date()
    const start = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime()
    if (!pendingId && this.feedHistoryDay === start &&
        now.getTime() - this.lastFeedHistoryQuery < FEED_HISTORY_REFRESH_MS) return
    const queryStart = pendingId ? Math.min(start, now.getTime() - FEED_TIMEOUT_MS) : start
    this.feedHistoryDay = start
    this.lastFeedHistoryQuery = now.getTime()
    this.setData({ feedHistoryLoading: true, feedHistoryError: false })
    const history = []
    const showError = () => {
      if (!this.unloaded) {
        this.setData({ feedHistoryError: true, feedHistoryLoading: false })
      }
    }
    const fetchPage = offset => {
      wx.request({
        url: config.onenet.apiBaseUrl + '/thingmodel/query-device-property-history?' +
          this.deviceQuery() + '&identifier=' + FEEDER_PROPERTIES.result +
          '&limit=' + FEED_HISTORY_PAGE_SIZE + '&offset=' + offset +
          '&sort=2&start_time=' + queryStart + '&end_time=' + now.getTime(),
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
          history.push(...list)
          if (pendingId && this.pendingFeedId === pendingId) {
            const receipt = readFeedHistory(list, queryStart, now.getTime())
              .find(record => record.id === pendingId)
            if (receipt) this.finishFeed(`${receipt.result} · ${receipt.id}`)
          }
          if (list.length === FEED_HISTORY_PAGE_SIZE) {
            fetchPage(offset + list.length)
            return
          }
          this.cloudFeedHistory = history
          this.completeFeedHistoryDay = start
          this.updateFeedHistory()
          this.setData({ feedHistoryLoading: false })
        },
        fail: showError
      })
    }
    fetchPage(0)
  },

  fetchWeightHistory() {
    if (!WEIGHT_HISTORY_ENABLED || this.unloaded || this.weightHistoryPending ||
        !this.data.feederData.hasWeight) return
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
            cloudStatus: '读取失败'
          })
          return
        }

        const properties = res.data.data
        const replyProperty = this.findProperty(properties, 'ai_reply')
        const propertyIds = config.onenet.properties
        const legacyFoodTrend = this.findProperty(
          properties,
          propertyIds.foodTrend
        )?.value
        const lastEatingProperty = this.findProperty(
          properties,
          propertyIds.lastEatingTime
        )
        const reply = readDailyAnalysis(replyProperty?.value)
        const reportedAt = reportTimestamp(replyProperty?.time)
        const weight = readRecentWeightGrams(this.findProperty(properties, WEIGHT_PROPERTY))
        const feederData = readFeederProperties(weight === null
          ? properties.filter(property => property?.identifier !== WEIGHT_PROPERTY) : properties)
        this.infraredCountAt = reportTimestamp(this.findProperty(properties, FEEDER_PROPERTIES.count)?.time)
        this.latestFeedProperty = this.findProperty(properties, FEEDER_PROPERTIES.result)
        if (this.pendingFeedId && feederData.feedReceipt?.id === this.pendingFeedId) {
          this.finishFeed(`${feederData.result} · ${feederData.feedReceipt.id}`)
        } else if (this.pendingFeedId && feederData.feedReceipt?.source === 'timer') {
          this.fetchFeedHistory(this.pendingFeedId)
        }
        const update = {
          cloudConnected: true,
          cloudStatus: '云端已同步',
          feederData,
          legacyFoodTrend: legacyFoodTrend == null ? '' : String(legacyFoodTrend),
          lastFeedLabel: feederData.feedReceipt?.source === 'timer'
            ? this.data.lastFeedLabel
            : (feederData.resultAt
              ? this.formatTime(new Date(feederData.resultAt)) + ' · ' + feederData.result
              : feederData.result),
          lastUpdated: this.formatTime(new Date())
        }

        const hasLastEating = lastEatingProperty?.value !== undefined

        if (hasLastEating) {
          update.lastEatingTime = String(lastEatingProperty.value)
        }
        if (this.pendingAnalysisId && reply?.id === this.pendingAnalysisId) {
          if (reply.state === 'running') {
            update.analysisStatus = '正在解读今日记录'
          } else {
            const ok = reply.state === 'ok' && reply.date === localDate() && reply.text.trim()
            if (ok) {
              update.aiAnalysis = reply.text
              update.lastAnalysisTime = reportedAt ? this.formatTime(new Date(reportedAt)) : ''
            }
            this.finishAnalysis(update, ok ? '' : (reply.state === 'error'
              ? reply.text : '今日记录已更新，请重新分析'))
          }
        } else if (this.pendingAnalysisId == null) {
          const today = reply?.state === 'ok' && reply.date === localDate()
          update.aiAnalysis = today ? reply.text : ''
          update.lastAnalysisTime = today && reportedAt ? this.formatTime(new Date(reportedAt)) : ''
        }

        this.setData(update)
        if (this.data.activeTab === 'ai') {
          this.fetchWeightHistory()
          this.updateFeedHistory()
          this.fetchFeedHistory()
        }
      },
      fail: () => {
        if (this.unloaded) return
        this.setData({
          cloudConnected: false,
          cloudStatus: '无法连接 OneNET'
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
      if (receipt?.code === 409) {
        this.finishFeed('设备正在出粮，请稍后再试')
      } else if (receipt?.code >= 400) {
        this.finishFeed('设备拒绝指令')
      }
      this.fetchCloudData()
    } catch {
      // Polling can still pick up the matching receipt after an HTTP timeout.
    }
  },

  fetchLatestWeightGrams() {
    return new Promise(resolve => {
      wx.request({
        url: config.onenet.apiBaseUrl + '/thingmodel/query-device-property?' +
          this.deviceQuery() + '&identifier=' + WEIGHT_PROPERTY,
        method: 'GET',
        header: { Authorization: config.onenet.authorization },
        timeout: 5000,
        success: res => {
          const properties = res.data?.data
          if (res.statusCode !== 200 || res.data?.code !== 0 || !Array.isArray(properties)) {
            resolve(null)
            return
          }
          resolve(readRecentWeightGrams(this.findProperty(properties, WEIGHT_PROPERTY)))
        },
        fail: () => resolve(null)
      })
    })
  },

  async analyzeWithDeepSeek() {
    const { dailyFeedSummary, feedHistoryError, deviceStatus, feederData } = this.data
    if (this.pendingAnalysisId || deviceStatus !== '1') return
    if (!dailyFeedSummary || feedHistoryError || dailyFeedSummary.date !== localDate()) {
      this.setData({ analysisStatus: '请等今日统计同步后再分析' })
      this.fetchFeedHistory()
      return
    }

    const id = `ai-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 10)}`
    const { date, manual, scheduled, latest } = dailyFeedSummary
    const hasTodayCount = feederData.hasCount && this.data.cloudConnected &&
      this.infraredCountAt && localDate(new Date(this.infraredCountAt)) === date
    const payload = {
      id,
      date,
      m: [manual.completed, manual.failed],
      t: [scheduled.completed, scheduled.failed],
      ir: hasTodayCount ? Number(feederData.count) : null,
      last: latest ? { time: latest.displayTime, timer: latest.scheduled, ok: latest.ok } : null
    }

    this.pendingAnalysisId = id
    this.setData({ isAnalyzing: true, analysisStatus: '正在读取最新余粮' })
    const finish = status => {
      if (this.unloaded || this.pendingAnalysisId !== id) return
      const update = {}
      this.finishAnalysis(update, status)
      this.setData(update)
    }
    this.analysisTimeout = setTimeout(() => finish('等待 AI 返回超时'), ANALYSIS_TIMEOUT_MS)

    try {
      payload.weight_g = await this.fetchLatestWeightGrams()
      if (this.unloaded || this.pendingAnalysisId !== id) return
      this.setData({ analysisStatus: '正在发送今日记录' })
      const reply = await this.setDeviceProperties({
        [FEEDER_PROPERTIES.aiInput]: JSON.stringify(payload)
      })
      if (this.unloaded || this.pendingAnalysisId !== id) return
      if (reply?.code === 409) {
        finish('设备已有分析任务，请稍后再试')
      } else if (reply?.code >= 400) {
        finish('设备未受理分析，请检查固件与报告')
      } else if (reply) {
        this.setData({ analysisStatus: '等待 AI 返回' })
      } else {
        this.setData({ analysisStatus: '未收到指令确认，请检查 OneNET 物模型' })
      }
      this.fetchCloudData()
    } catch {
      // The device can still reply after the property request times out.
      if (!this.unloaded && this.pendingAnalysisId === id) {
        this.setData({ analysisStatus: '请求连接超时，继续等待设备回执' })
      }
    }
  }
})
