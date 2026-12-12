/**
 * @file query_service.cpp
 * @brief QueryService RPC 参数校验、查询调用和 protobuf response 转换。
 *
 * 调用链为客户端 protobuf -> QueryService handler -> QueryManager/MySQL
 * 或 HostManager 内存 fallback -> C++ record -> protobuf repeated/分页字段。
 * 本层不直接拼接 SQL，也不修改实时 host 状态。
 */

#include "rpc/query_service.h"
#include "rpc/health_score_mapper.h"
#include "rpc/query_rate_mapper.h"

#include "rpc/softirq_detail_mapper.h"

#include <algorithm>
#include <iostream>

namespace monitor {

QueryServiceImpl::QueryServiceImpl(QueryManager* query_manager,
                                   HostManager* host_manager)
    : query_manager_(query_manager), host_manager_(host_manager) {}

TimeRange QueryServiceImpl::ConvertTimeRange(
    const ::monitor::proto::TimeRange& proto_range) {
  // API 当前按 seconds 传递时间；统一转换为 QueryManager 使用的时钟类型。
  TimeRange range;
  range.start_time = std::chrono::system_clock::from_time_t(
      proto_range.start_time().seconds());
  range.end_time =
      std::chrono::system_clock::from_time_t(proto_range.end_time().seconds());
  return range;
}

void QueryServiceImpl::SetTimestamp(
    ::google::protobuf::Timestamp* ts,
    const std::chrono::system_clock::time_point& tp) {
  // response Timestamp 当前只写秒，保持现有接口精度语义。
  auto seconds =
      std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch())
          .count();
  ts->set_seconds(seconds);
  ts->set_nanos(0);
}

::grpc::Status QueryServiceImpl::QueryPerformance(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryPerformanceRequest* request,
    ::monitor::proto::QueryPerformanceResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  // 验证时间范围
  TimeRange time_range = ConvertTimeRange(request->time_range());
  if (!query_manager_->ValidateTimeRange(time_range)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid time range: start_time > end_time");
  }

  int page = request->pagination().page();
  int page_size = request->pagination().page_size();
  if (page < 1) page = 1;
  if (page_size < 1) page_size = 100;

  int total_count = 0;
  auto records = query_manager_->QueryPerformance(
      request->server_name(), time_range, page, page_size, &total_count);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_records();
    proto_rec->set_server_name(rec.server_name);
    SetTimestamp(proto_rec->mutable_timestamp(), rec.timestamp);
    proto_rec->set_cpu_percent(rec.cpu_percent);
    proto_rec->set_usr_percent(rec.usr_percent);
    proto_rec->set_system_percent(rec.system_percent);
    proto_rec->set_nice_percent(rec.nice_percent);
    proto_rec->set_idle_percent(rec.idle_percent);
    proto_rec->set_io_wait_percent(rec.io_wait_percent);
    proto_rec->set_irq_percent(rec.irq_percent);
    proto_rec->set_soft_irq_percent(rec.soft_irq_percent);
    proto_rec->set_load_avg_1(rec.load_avg_1);
    proto_rec->set_load_avg_3(rec.load_avg_3);
    proto_rec->set_load_avg_15(rec.load_avg_15);
    proto_rec->set_mem_used_percent(rec.mem_used_percent);
    proto_rec->set_mem_total(rec.mem_total);
    proto_rec->set_mem_free(rec.mem_free);
    proto_rec->set_mem_avail(rec.mem_avail);
    proto_rec->set_disk_util_percent(rec.disk_util_percent);
    proto_rec->set_send_rate(rec.send_rate);
    proto_rec->set_rcv_rate(rec.rcv_rate);
    proto_rec->set_score(rec.score);
    PopulateHealthScoreFields(rec, proto_rec);
    PopulatePerformanceRateFields(rec, proto_rec);
  }

  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QueryTrend(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryTrendRequest* request,
    ::monitor::proto::QueryTrendResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  TimeRange time_range = ConvertTimeRange(request->time_range());
  if (!query_manager_->ValidateTimeRange(time_range)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid time range: start_time > end_time");
  }

  auto records = query_manager_->QueryTrend(request->server_name(), time_range,
                                            request->interval_seconds());

  for (const auto& rec : records) {
    auto* proto_rec = response->add_records();
    proto_rec->set_server_name(rec.server_name);
    SetTimestamp(proto_rec->mutable_timestamp(), rec.timestamp);
    proto_rec->set_cpu_percent(rec.cpu_percent);
    proto_rec->set_usr_percent(rec.usr_percent);
    proto_rec->set_system_percent(rec.system_percent);
    proto_rec->set_io_wait_percent(rec.io_wait_percent);
    proto_rec->set_load_avg_1(rec.load_avg_1);
    proto_rec->set_load_avg_3(rec.load_avg_3);
    proto_rec->set_load_avg_15(rec.load_avg_15);
    proto_rec->set_mem_used_percent(rec.mem_used_percent);
    proto_rec->set_disk_util_percent(rec.disk_util_percent);
    proto_rec->set_send_rate(rec.send_rate);
    proto_rec->set_rcv_rate(rec.rcv_rate);
    proto_rec->set_score(rec.score);
    PopulateHealthScoreFields(rec, proto_rec);
    PopulatePerformanceRateFields(rec, proto_rec);
  }

  response->set_interval_seconds(request->interval_seconds());

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QueryAnomaly(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryAnomalyRequest* request,
    ::monitor::proto::QueryAnomalyResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  TimeRange time_range = ConvertTimeRange(request->time_range());
  if (!query_manager_->ValidateTimeRange(time_range)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid time range: start_time > end_time");
  }

  AnomalyThresholds thresholds;
  thresholds.cpu_threshold =
      request->cpu_threshold() > 0 ? request->cpu_threshold() : 80.0f;
  thresholds.mem_threshold =
      request->mem_threshold() > 0 ? request->mem_threshold() : 90.0f;
  thresholds.disk_threshold =
      request->disk_threshold() > 0 ? request->disk_threshold() : 85.0f;
  thresholds.change_rate_threshold = request->change_rate_threshold() > 0
                                         ? request->change_rate_threshold()
                                         : 0.5f;

  int page = request->pagination().page();
  int page_size = request->pagination().page_size();
  if (page < 1) page = 1;
  if (page_size < 1) page_size = 100;

  int total_count = 0;
  auto records =
      query_manager_->QueryAnomaly(request->server_name(), time_range,
                                   thresholds, page, page_size, &total_count);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_anomalies();
    proto_rec->set_server_name(rec.server_name);
    SetTimestamp(proto_rec->mutable_timestamp(), rec.timestamp);
    proto_rec->set_anomaly_type(rec.anomaly_type);
    proto_rec->set_severity(rec.severity);
    proto_rec->set_value(rec.value);
    proto_rec->set_threshold(rec.threshold);
    proto_rec->set_metric_name(rec.metric_name);
  }

  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QueryScoreRank(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryScoreRankRequest* request,
    ::monitor::proto::QueryScoreRankResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  SortOrder order = (request->order() == ::monitor::proto::ASC)
                        ? SortOrder::ASC
                        : SortOrder::DESC;

  int page = request->pagination().page();
  int page_size = request->pagination().page_size();
  if (page < 1) page = 1;
  if (page_size < 1) page_size = 100;

  int total_count = 0;
  const ScoreKind score_kind =
      request->score_kind() == monitor::proto::HEALTH_SCORE
          ? ScoreKind::HEALTH
          : ScoreKind::RESOURCE;
  auto records = query_manager_->QueryScoreRank(
      order, score_kind, page, page_size, &total_count);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_servers();
    proto_rec->set_server_name(rec.server_name);
    proto_rec->set_score(rec.score);
    PopulateHealthScoreFields(rec, proto_rec);
    SetTimestamp(proto_rec->mutable_last_update(), rec.last_update);
    proto_rec->set_status(rec.status == ServerStatus::ONLINE
                              ? ::monitor::proto::ONLINE
                              : ::monitor::proto::OFFLINE);
    proto_rec->set_cpu_percent(rec.cpu_percent);
    proto_rec->set_mem_used_percent(rec.mem_used_percent);
    proto_rec->set_disk_util_percent(rec.disk_util_percent);
    proto_rec->set_load_avg_1(rec.load_avg_1);
  }

  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QueryLatestScore(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryLatestScoreRequest* request,
    ::monitor::proto::QueryLatestScoreResponse* response) {
  (void)context;
  (void)request;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  ClusterStats stats;
  auto records = query_manager_->QueryLatestScore(&stats);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_servers();
    proto_rec->set_server_name(rec.server_name);
    proto_rec->set_score(rec.score);
    PopulateHealthScoreFields(rec, proto_rec);
    SetTimestamp(proto_rec->mutable_last_update(), rec.last_update);
    proto_rec->set_status(rec.status == ServerStatus::ONLINE
                              ? ::monitor::proto::ONLINE
                              : ::monitor::proto::OFFLINE);
    proto_rec->set_cpu_percent(rec.cpu_percent);
    proto_rec->set_mem_used_percent(rec.mem_used_percent);
    proto_rec->set_disk_util_percent(rec.disk_util_percent);
    proto_rec->set_load_avg_1(rec.load_avg_1);
  }

  auto* proto_stats = response->mutable_cluster_stats();
  proto_stats->set_total_servers(stats.total_servers);
  proto_stats->set_online_servers(stats.online_servers);
  proto_stats->set_offline_servers(stats.offline_servers);
  proto_stats->set_avg_score(stats.avg_score);
  proto_stats->set_max_score(stats.max_score);
  proto_stats->set_min_score(stats.min_score);
  proto_stats->set_best_server(stats.best_server);
  proto_stats->set_worst_server(stats.worst_server);
  proto_stats->set_avg_health_score(stats.avg_health_score);
  proto_stats->set_max_health_score(stats.max_health_score);
  proto_stats->set_min_health_score(stats.min_health_score);
  proto_stats->set_healthiest_server(stats.healthiest_server);
  proto_stats->set_least_healthy_server(stats.least_healthy_server);

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QueryNetDetail(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryDetailRequest* request,
    ::monitor::proto::QueryNetDetailResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  TimeRange time_range = ConvertTimeRange(request->time_range());
  if (!query_manager_->ValidateTimeRange(time_range)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid time range: start_time > end_time");
  }

  int page = request->pagination().page();
  int page_size = request->pagination().page_size();
  if (page < 1) page = 1;
  if (page_size < 1) page_size = 100;

  int total_count = 0;
  auto records = query_manager_->QueryNetDetail(
      request->server_name(), time_range, page, page_size, &total_count);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_records();
    proto_rec->set_server_name(rec.server_name);
    proto_rec->set_net_name(rec.net_name);
    SetTimestamp(proto_rec->mutable_timestamp(), rec.timestamp);
    proto_rec->set_err_in(rec.err_in);
    proto_rec->set_err_out(rec.err_out);
    proto_rec->set_drop_in(rec.drop_in);
    proto_rec->set_drop_out(rec.drop_out);
    proto_rec->set_rcv_bytes_rate(rec.rcv_bytes_rate);
    proto_rec->set_snd_bytes_rate(rec.snd_bytes_rate);
    proto_rec->set_rcv_packets_rate(rec.rcv_packets_rate);
    proto_rec->set_snd_packets_rate(rec.snd_packets_rate);
    PopulateNetRateFields(rec, proto_rec);
  }

  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QueryDiskDetail(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryDetailRequest* request,
    ::monitor::proto::QueryDiskDetailResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  TimeRange time_range = ConvertTimeRange(request->time_range());
  if (!query_manager_->ValidateTimeRange(time_range)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid time range: start_time > end_time");
  }

  int page = request->pagination().page();
  int page_size = request->pagination().page_size();
  if (page < 1) page = 1;
  if (page_size < 1) page_size = 100;

  int total_count = 0;
  auto records = query_manager_->QueryDiskDetail(
      request->server_name(), time_range, page, page_size, &total_count);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_records();
    proto_rec->set_server_name(rec.server_name);
    proto_rec->set_disk_name(rec.disk_name);
    SetTimestamp(proto_rec->mutable_timestamp(), rec.timestamp);
    proto_rec->set_read_bytes_per_sec(rec.read_bytes_per_sec);
    proto_rec->set_write_bytes_per_sec(rec.write_bytes_per_sec);
    proto_rec->set_read_iops(rec.read_iops);
    proto_rec->set_write_iops(rec.write_iops);
    proto_rec->set_avg_read_latency_ms(rec.avg_read_latency_ms);
    proto_rec->set_avg_write_latency_ms(rec.avg_write_latency_ms);
    proto_rec->set_util_percent(rec.util_percent);
    PopulateDiskRateFields(rec, proto_rec);
  }

  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QueryMemDetail(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryDetailRequest* request,
    ::monitor::proto::QueryMemDetailResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  TimeRange time_range = ConvertTimeRange(request->time_range());
  if (!query_manager_->ValidateTimeRange(time_range)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid time range: start_time > end_time");
  }

  int page = request->pagination().page();
  int page_size = request->pagination().page_size();
  if (page < 1) page = 1;
  if (page_size < 1) page_size = 100;

  int total_count = 0;
  auto records = query_manager_->QueryMemDetail(
      request->server_name(), time_range, page, page_size, &total_count);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_records();
    proto_rec->set_server_name(rec.server_name);
    SetTimestamp(proto_rec->mutable_timestamp(), rec.timestamp);
    proto_rec->set_total(rec.total);
    proto_rec->set_free(rec.free);
    proto_rec->set_avail(rec.avail);
    proto_rec->set_buffers(rec.buffers);
    proto_rec->set_cached(rec.cached);
    proto_rec->set_active(rec.active);
    proto_rec->set_inactive(rec.inactive);
    proto_rec->set_dirty(rec.dirty);
    PopulateMemRateFields(rec, proto_rec);
  }

  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);

  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::QuerySoftIrqDetail(
    ::grpc::ServerContext* context,
    const ::monitor::proto::QueryDetailRequest* request,
    ::monitor::proto::QuerySoftIrqDetailResponse* response) {
  (void)context;

  if (!query_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Query manager not initialized");
  }

  TimeRange time_range = ConvertTimeRange(request->time_range());
  if (!query_manager_->ValidateTimeRange(time_range)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid time range: start_time > end_time");
  }

  int page = request->pagination().page();
  int page_size = request->pagination().page_size();
  if (page < 1) page = 1;
  if (page_size < 1) page_size = 100;

  int total_count = 0;
  auto records = query_manager_->QuerySoftIrqDetail(
      request->server_name(), time_range, page, page_size, &total_count);

  for (const auto& rec : records) {
    auto* proto_rec = response->add_records();
    proto_rec->set_server_name(rec.server_name);
    proto_rec->set_cpu_name(rec.cpu_name);
    SetTimestamp(proto_rec->mutable_timestamp(), rec.timestamp);
    PopulateSoftIrqRateFields(rec, proto_rec);
  }

  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);

  return grpc::Status::OK;
}

void QueryServiceImpl::SetIncident(const diagnostics::IncidentRecord& incident,
                                   ::monitor::proto::Incident* output) {
  // Incident 是 C++ root-cause/evidence 聚合到跨进程 protobuf 的边界；
  // repeated root_causes/evidence 保留可追溯关联，不压缩成单一摘要。
  output->set_id(incident.id);
  output->set_server_name(incident.server_name);
  output->set_severity(incident.severity);
  output->set_state(incident.state);
  output->set_active(incident.active);
  output->set_start_time_ms(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          incident.start_time.time_since_epoch())
          .count());
  output->set_end_time_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
                              incident.end_time.time_since_epoch())
                              .count());

  for (const auto& cause : incident.root_causes) {
    auto* proto_cause = output->add_root_causes();
    proto_cause->set_type(diagnostics::RootCauseTypeName(cause.type));
    proto_cause->set_confidence(cause.confidence);
    for (const auto& evidence_id : cause.evidence_ids) {
      proto_cause->add_evidence_ids(evidence_id);
    }
    proto_cause->set_summary(cause.summary);
  }

  for (const auto& evidence : incident.evidence) {
    auto* proto_evidence = output->add_evidence();
    proto_evidence->set_id(evidence.id);
    proto_evidence->set_type(diagnostics::EvidenceTypeName(evidence.type));
    proto_evidence->set_source(evidence.source);
    proto_evidence->set_target(evidence.target);
    proto_evidence->set_value(evidence.value);
    proto_evidence->set_unit(evidence.unit);
    proto_evidence->set_severity(evidence.severity);
    proto_evidence->set_timestamp_ms(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            evidence.timestamp.time_since_epoch())
            .count());
    proto_evidence->set_detail(evidence.detail);
  }
}

::grpc::Status QueryServiceImpl::GetIncidents(
    ::grpc::ServerContext* context,
    const ::monitor::proto::GetIncidentsRequest* request,
    ::monitor::proto::GetIncidentsResponse* response) {
  // MySQL 和内存 IncidentStore 二选一：只有持久化可用且未降级时分页由
  // QueryManager 执行，否则先取内存全量再在本层做页切片。
  (void)context;
  if (!host_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Host manager not initialized");
  }

  auto start_time = std::chrono::system_clock::time_point::min();
  auto end_time = std::chrono::system_clock::time_point::max();
  if (request->has_time_range()) {
    const auto range = ConvertTimeRange(request->time_range());
    start_time = range.start_time;
    end_time = range.end_time;
  }
  const int page = std::max(1, request->pagination().page());
  const int requested_size = request->pagination().page_size();
  const int page_size = requested_size < 1 ? 100 : std::min(requested_size, 1000);
  auto stored = query_manager_ && !host_manager_->IsDiagnosticPersistenceDegraded()
      ? query_manager_->QueryIncidents(
            request->server_name(), TimeRange{start_time, end_time},
            request->root_cause(), request->severity(), page, page_size)
      : std::nullopt;
  if (context) context->AddInitialMetadata("kernscope-incident-source", stored ? "mysql" : "memory");
  auto incidents = stored ? std::move(stored->records) : host_manager_->GetIncidents(
      request->server_name(), start_time, end_time, request->root_cause(), request->severity());
  const int total_count = stored ? stored->total_count : static_cast<int>(incidents.size());
  const auto offset = static_cast<std::uint64_t>(page - 1) * page_size;
  const std::size_t begin = stored ? 0 : std::min<std::uint64_t>(offset, incidents.size());
  const std::size_t end = std::min(incidents.size(), begin + static_cast<std::size_t>(page_size));
  if (!stored) {
    for (std::size_t index = begin; index < end; ++index) {
      incidents[index].id = host_manager_->PublishIncidentId(incidents[index].id);
    }
  }
  for (std::size_t index = begin; index < end; ++index) {
    SetIncident(incidents[index], response->add_incidents());
  }
  response->set_total_count(total_count);
  response->set_page(page);
  response->set_page_size(page_size);
  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::GetIncidentDetail(
    ::grpc::ServerContext* context,
    const ::monitor::proto::GetIncidentDetailRequest* request,
    ::monitor::proto::GetIncidentDetailResponse* response) {
  (void)context;
  if (!host_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Host manager not initialized");
  }
  const auto api_id = request->incident_id();
  const auto sql_id = host_manager_->ResolveSqlIncidentId(api_id);
  std::optional<IncidentDetail> stored;
  // An explicit, uncommitted memory alias does not correspond to a SQL row.
  if (sql_id && query_manager_ && !host_manager_->IsDiagnosticPersistenceDegraded()) {
    stored = query_manager_->QueryIncident(*sql_id);
  }
  if (context) context->AddInitialMetadata("kernscope-incident-source", stored ? "mysql" : "memory");
  auto incident = stored ? std::move(stored->record)
                         : host_manager_->GetIncidentForFallback(api_id);
  if (!incident) {
    return grpc::Status(grpc::StatusCode::NOT_FOUND, "Incident not found");
  }
  incident->id = api_id;  // Keep a valid issued memory alias stable after commit.
  SetIncident(*incident, response->mutable_incident());
  return grpc::Status::OK;
}

::grpc::Status QueryServiceImpl::GetActiveDiagnosis(
    ::grpc::ServerContext* context,
    const ::monitor::proto::GetActiveDiagnosisRequest* request,
    ::monitor::proto::GetActiveDiagnosisResponse* response) {
  (void)context;
  if (!host_manager_) {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "Host manager not initialized");
  }
  auto stored = query_manager_ && !host_manager_->IsDiagnosticPersistenceDegraded()
      ? query_manager_->QueryActiveIncidents(request->server_name())
      : std::nullopt;
  if (context) context->AddInitialMetadata("kernscope-incident-source", stored ? "mysql" : "memory");
  auto incidents = stored ? std::move(*stored) : host_manager_->GetActiveIncidents(request->server_name());
  for (auto& incident : incidents) {
    if (!stored) incident.id = host_manager_->PublishIncidentId(incident.id);
    SetIncident(incident, response->add_incidents());
  }
  return grpc::Status::OK;
}

}  // namespace monitor
