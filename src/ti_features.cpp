#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <cmath>
#include <exception>
#include <math.h>
#include <dlfcn.h>
#include <MESA/stream.h>
#include <MESA/MESA_prof_load.h>
#include <MESA/MESA_handle_logger.h>
#include <MESA/field_stat2.h>
#include <fstream>
#include <sstream>
#include <vector>
#include <cstring>
#include <search.h>

#include "ti_features.h"
#include "feature_config.h"
#include "feat_state.h"
#include "calc_basic.h"
#include "calc_iat.h"
#include "calc_burst.h"
#include "calc_freq_domain.h"
#include "calc_sequence.h"
#include "calc_payload.h"
#include "calc_protocol.h"
#include "calc_behavior.h"
#include "calc_window.h"

// 模块标识符用于日志
#define TI_FEATURES "ti_features"

#define GIT_VERSION_CATTER(v) __attribute__((__used__)) const char * GIT_VERSION_##v = NULL
#define GIT_VERSION_EXPAND(v) GIT_VERSION_CATTER(v)

/* VERSION TAG */
#ifdef GIT_VERSION
GIT_VERSION_EXPAND(GIT_VERSION);
#else
static __attribute__((__used__)) const char * GIT_VERSION_UNKNOWN = NULL;
#endif
#undef GIT_VERSION_CATTER
#undef GIT_VERSION_EXPAND

static inline int sni_bridge_enabled()
{
    return g_feat_config.sni_bridge_flag && g_feat_config.sni_bridge_id >= 0;
}

// ============================================================================
// 流量处理主函数
// ============================================================================

UCHAR traffic_process(struct streaminfo *a_stream, void **pme, int thread_seq,
                      void *a_packet, stream_type a_stream_type)
{
    if (!a_stream || !pme) {
        MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_DEBUG, TI_FEATURES,
            "traffic_process invalid args: a_stream=%p, pme=%p, thread_seq=%d",
            a_stream, pme, thread_seq);
        return APP_STATE_DROPME;
    }

    flow_feature_state_t* state = (flow_feature_state_t*)*pme;

    // 获取时间戳
    struct timeval cur_time = {};
    unsigned long long ts_us = 0;

    if (g_feat_config.run_mode == 0) {
        get_rawpkt_opt_from_streaminfo(a_stream, RAW_PKT_GET_TIMESTAMP, &cur_time);
        ts_us = cur_time.tv_sec * 1000000ULL + cur_time.tv_usec;
    } else {
        int time_val_len = sizeof(ts_us);
        sapp_get_platform_opt(SPO_CURTIME_TIMET_MS, &ts_us, &time_val_len);
        ts_us *= 1000;  // ms 转 us
    }

    // 获取包信息
    struct iphdr *iph = (struct iphdr *)a_packet;
    struct tcphdr *tcph = NULL;
    unsigned int pkt_len = 0;
    unsigned int payload_len = 0;
    unsigned int l2_len = 0;
    unsigned int l3_len = 0;
    unsigned int l4_len = 0;
    int direction = DIR_UNKNOWN;
    int raw_tot_len = 0;
    int raw_pkt_type = __ADDR_TYPE_INIT;
    unsigned char* packet_bytes = (unsigned char*)a_packet;

    if (a_stream_type == TCP) {
        if (a_stream->ptcpdetail) {
            payload_len = a_stream->ptcpdetail->datalen;
        }
        if (packet_bytes && iph) {
            l3_len = (unsigned int)(iph->ihl * 4);
            tcph = (struct tcphdr *)(packet_bytes + l3_len);
            if (tcph) {
                l4_len = (unsigned int)(tcph->doff * 4);
            }
            pkt_len = payload_len + l3_len + l4_len;
        } else {
            pkt_len = payload_len;
        }
        direction = a_stream->curdir;
    } 
    else if (a_stream_type == UDP) {
        if (a_stream->pudpdetail) {
            payload_len = a_stream->pudpdetail->datalen;
        }
        if (iph) {
            l3_len = (unsigned int)(iph->ihl * 4);
        }
        l4_len = 8;
        pkt_len = payload_len + l4_len + l3_len;  // UDP header 8 bytes
        direction = a_stream->curdir;
    }

    // 若原始包从 L2 开始，使用总长度反推出 L2 头长度并补齐到 pkt_len。
    if (get_rawpkt_opt_from_streaminfo(a_stream, RAW_PKT_GET_TOT_LEN, &raw_tot_len) == 0 &&
        get_rawpkt_opt_from_streaminfo(a_stream, RAW_PKT_GET_RAW_PKT_TYPE, &raw_pkt_type) == 0) {
        if (raw_pkt_type == ADDR_TYPE_MAC ||
            raw_pkt_type == ADDR_TYPE_VLAN ||
            raw_pkt_type == ADDR_TYPE_MAC_IN_MAC) {
            unsigned int l3_l4_payload_len = l3_len + l4_len + payload_len;
            if (raw_tot_len >= (int)l3_l4_payload_len) {
                l2_len = (unsigned int)(raw_tot_len - (int)l3_l4_payload_len);
                pkt_len += l2_len;
            }
        }
    }

    // 状态机处理
    UCHAR state_flag = 0;
    switch (a_stream_type) {
        case TCP:
            state_flag = a_stream->pktstate;
            break;
        case UDP:
            state_flag = a_stream->opstate;
            break;
        default:
            break;
    }

    switch (state_flag) {
        case OP_STATE_PENDING: {
            // 初始化流状态
            if (!state) {
                state = (flow_feature_state_t*)dictator_malloc(thread_seq, sizeof(flow_feature_state_t));
                if (!state) {
                    MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES, "%s dictator_malloc failed, size=%zu", printaddr(&a_stream->addr, thread_seq), sizeof(flow_feature_state_t));
                    return APP_STATE_DROPME;
                }
                if (flow_state_init(state) != 0) {
                    MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES, "%s flow_state_init failed", printaddr(&a_stream->addr, thread_seq));
                    dictator_free(thread_seq, state);
                    return APP_STATE_DROPME;
                }

                state->flow_start_us = ts_us;
                *pme = state;
                MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_DEBUG, TI_FEATURES,
                    "%s New flow created (TCP/UDP)", printaddr(&a_stream->addr, thread_seq));
            }

            /* fall through: 首包继续执行 DATA 分支统计逻辑 */
        }

        case OP_STATE_DATA: {
            if (!state) break;

            if (flow_state_collect_packet(state, direction, pkt_len, l3_len, l4_len, payload_len, ts_us) != 0) {
                MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES,
                    "%s Sequence allocation failed after %u packets, discarding incomplete flow",
                    printaddr(&a_stream->addr, thread_seq), state->sequence_packets);
                flow_state_destroy(state);
                dictator_free(thread_seq, state);
                *pme = NULL;
                return APP_STATE_DROPME;
            }

            // 每包更新协议头统计（按开关控制）
            if (iph && g_feat_config.enable_protocol && g_feat_config.enable_protocol_ip) {
                calc_protocol_ip_update(state, iph);
            }
            if (g_feat_config.enable_protocol_port &&
                a_stream->addr.addrtype == ADDR_TYPE_IPV4) {
                struct stream_tuple4_v4 *paddr = (struct stream_tuple4_v4 *)a_stream->addr.paddr;
                if (paddr) {
                    calc_protocol_port_update(state, paddr->source, paddr->dest);
                }
            }

            if (a_stream_type == UDP) {
                state->udp_packets++;
            }

            // 更新 TCP 标志统计（按开关控制）
            if (a_stream_type == TCP && tcph &&
                (g_feat_config.enable_protocol_tcp_flags ||
                 g_feat_config.enable_protocol_tcp_window)) {
                calc_protocol_tcp_update(state, tcph, payload_len, ntohs(tcph->window),
                                         direction, ntohl(tcph->seq), ts_us);
            } else if (a_stream_type == UDP && g_feat_config.enable_protocol && g_feat_config.enable_protocol_udp) {
                unsigned int udp_len = payload_len + 8;
                running_stats_update(&state->udp_len_stats, (double)udp_len);
                flow_sequence_push(state, &state->udp_len_seq, &udp_len);
            }

            // 更新 Payload 统计（按开关控制）
            if (g_feat_config.enable_payload && payload_len > 0 && iph && packet_bytes) {
                unsigned char* payload = packet_bytes + iph->ihl * 4;
                if (a_stream_type == TCP && tcph) {
                    payload += tcph->doff * 4;
                } else if (a_stream_type == UDP) {
                    payload += 8;  // UDP header
                }
                if (g_feat_config.enable_payload_magic)
                    calc_payload_magic(state, payload, payload_len);
                if (g_feat_config.enable_payload_stats || g_feat_config.enable_payload_size)
                    calc_payload_stats(state, payload, payload_len);
            }

            break;
        }

        case OP_STATE_CLOSE: {
            if (!state) break;

            MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_DEBUG, TI_FEATURES,
                "%s Flow closing, total_packets=%lu, duration_us=%llu",
                printaddr(&a_stream->addr, thread_seq), state->total_packets,
                state->last_pkt_us - state->flow_start_us);

            // 计算所有特征并输出
            cJSON* output = flow_state_compute_features(state, a_stream, thread_seq, a_stream_type);

            if (output && (g_feat_config.send_kafka_flag || g_feat_config.output_to_log || g_feat_config.feature_bridge_flag)) {
                char* out = cJSON_PrintUnformatted(output);
                if (out) {
                    if (g_feat_config.send_kafka_flag) {
                        string topic = (string)g_feat_config.topic_name;
                        int send_ret = g_feat_config.kafka_producer->SendData(topic, (void*)out, strlen(out));
                        if (send_ret != 0) {
                            MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES,
                                "%s Kafka SendData failed, ret=%d, outq_len=%d",
                                printaddr(&a_stream->addr, thread_seq),
                                send_ret,
                                g_feat_config.kafka_producer->MessageInQueue());
                        }
                    }

                    if (g_feat_config.output_to_log) {
                        MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_DEBUG, TI_FEATURES,
                            "%s send_kafka JSON is %s.", printaddr(&a_stream->addr, thread_seq), out);
                    }

                    // Bridge 输出：复制 JSON 字符串并通过 bridge 传递给其他插件
                    if (g_feat_config.feature_bridge_flag && g_feat_config.feature_bridge_id >= 0) {
                        char* bridge_data = strdup(out);  // 复制一份 JSON 字符串
                        if (bridge_data) {
                            stream_bridge_async_data_put(a_stream, g_feat_config.feature_bridge_id, bridge_data);
                            MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_DEBUG, TI_FEATURES,
                                "%s Feature JSON sent to bridge, id=%d, len=%zu",
                                printaddr(&a_stream->addr, thread_seq), g_feat_config.feature_bridge_id, strlen(bridge_data));
                        } else {
                            MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES,
                                "%s Failed to duplicate JSON for bridge", printaddr(&a_stream->addr, thread_seq));
                        }
                    }

                    cJSON_free(out);
                } else {
                    MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES,
                        "Failed to serialize JSON for %u samples", state->sequence_packets);
                }
            }

            if (output) {
                cJSON_Delete(output);
            }

            // 释放流状态
            flow_state_destroy(state);
            dictator_free(thread_seq, state);
            *pme = NULL;

            return APP_STATE_DROPME;
        }

        default:
            break;
    }

    return APP_STATE_GIVEME;
}

// ============================================================================
// 特征计算主函数
// ============================================================================

static void add_flow_tuple_identifier(cJSON* output,
                                      struct streaminfo* a_stream,
                                      stream_type a_stream_type)
{
    if (!output || !a_stream) return;

    char s_ip_str[64] = {0};
    char d_ip_str[64] = {0};

    // 优先写入创建时间，保持基础标识字段在 JSON 开头
    if (a_stream_type == TCP && a_stream->ptcpdetail) {
        cJSON_AddNumberToObject(output, "createtime", a_stream->ptcpdetail->createtime);
    } else {
        cJSON_AddNumberToObject(output, "createtime", 0);
    }

    if (a_stream->addr.addrtype == ADDR_TYPE_IPV4) {
        struct stream_tuple4_v4 *paddr = (struct stream_tuple4_v4 *)a_stream->addr.paddr;
        if (paddr) {
            inet_ntop(AF_INET, &paddr->saddr, s_ip_str, sizeof(s_ip_str));
            inet_ntop(AF_INET, &paddr->daddr, d_ip_str, sizeof(d_ip_str));
            cJSON_AddStringToObject(output, "src_ip", s_ip_str);
            cJSON_AddStringToObject(output, "dst_ip", d_ip_str);
            cJSON_AddNumberToObject(output, "src_port", ntohs(paddr->source));
            cJSON_AddNumberToObject(output, "dst_port", ntohs(paddr->dest));
        }
    } else if (a_stream->addr.addrtype == ADDR_TYPE_IPV6) {
        struct stream_tuple4_v6 *paddr6 = (struct stream_tuple4_v6 *)a_stream->addr.paddr;
        if (paddr6) {
            inet_ntop(AF_INET6, &paddr6->saddr, s_ip_str, sizeof(s_ip_str));
            inet_ntop(AF_INET6, &paddr6->daddr, d_ip_str, sizeof(d_ip_str));
            cJSON_AddStringToObject(output, "src_ip", s_ip_str);
            cJSON_AddStringToObject(output, "dst_ip", d_ip_str);
            cJSON_AddNumberToObject(output, "src_port", ntohs(paddr6->source));
            cJSON_AddNumberToObject(output, "dst_port", ntohs(paddr6->dest));
        }
    }

    cJSON_AddNumberToObject(output, "trans_proto", a_stream_type);
    cJSON_AddNumberToObject(output, "stream_dir", a_stream->curdir);
}

static void populate_features(flow_feature_state_t* state, cJSON* output,
                              struct streaminfo* a_stream, stream_type a_stream_type)
{
    add_flow_tuple_identifier(output, a_stream, a_stream_type);

    // 从 bridge 获取 SNI（如果配置了 sni_bridge_flag）
    if (sni_bridge_enabled()) {
        char* sni = (char*)stream_bridge_async_data_get(a_stream, g_feat_config.sni_bridge_id);
        if (sni != NULL) {
            cJSON_AddStringToObject(output, "sni", sni);
        }
    }

    // 基础特征
    if (g_feat_config.enable_basic)
        calc_derived_basic(state, output);

    // IAT 特征
    if (g_feat_config.enable_iat)
        calc_derived_iat(state, output);

    // Burst 特征
    if (g_feat_config.enable_burst)
        calc_burst_statistics(state, output);

    // 协议特征
    if (g_feat_config.enable_protocol)
        calc_derived_protocol(state, output);

    // Payload 特征
    if (g_feat_config.enable_payload)
        calc_derived_payload(state, output);

    // 序列特征
    if (g_feat_config.enable_sequence)
        calc_derived_sequence(state, output);

    // FFT 频域特征
    if (g_feat_config.enable_fft)
        calc_derived_fft(state, output);

    // 窗口特征
    if (g_feat_config.enable_window)
        calc_derived_window(state, output);

    // 行为特征
    if (g_feat_config.enable_behavior)
        calc_derived_behavior(state, output);

    // 添加流基本信息
    cJSON_AddNumberToObject(output, "total_packets", state->total_packets);
    cJSON_AddNumberToObject(output, "fwd_packets", state->fwd_packets);
    cJSON_AddNumberToObject(output, "bwd_packets", state->bwd_packets);
    cJSON_AddNumberToObject(output, "total_bytes", state->total_bytes);
    cJSON_AddNumberToObject(output, "fwd_bytes", state->fwd_bytes);
    cJSON_AddNumberToObject(output, "bwd_bytes", state->bwd_bytes);

    cJSON_AddNumberToObject(output, "sequence_packets", state->sequence_packets);
    cJSON_AddNumberToObject(output, "sequence_truncated", state->sequence_truncated);
    cJSON_AddNumberToObject(output, "sequence_coverage", state->total_packets ?
        (double)state->sequence_packets / state->total_packets : 0);
    if (g_feat_config.enable_sequence && g_feat_config.enable_rate_sequences)
        cJSON_AddNumberToObject(output, "rate_sequence_truncated", state->rate_sequence_truncated);

    // TCP 特征
    cJSON_AddNumberToObject(output, "tcp_syn_count", state->tcp_syn_count);
    cJSON_AddNumberToObject(output, "tcp_fin_count", state->tcp_fin_count);
    cJSON_AddNumberToObject(output, "tcp_rst_count", state->tcp_rst_count);
    cJSON_AddNumberToObject(output, "tcp_ack_count", state->tcp_ack_count);

}

cJSON* flow_state_compute_features(flow_feature_state_t* state,
                                    struct streaminfo* a_stream,
                                    int thread_seq,
                                    stream_type a_stream_type)
{
    if (!state) return NULL;

    cJSON* output = cJSON_CreateObject();
    if (!output) {
        MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES,
            "Failed to allocate JSON for %u samples", state->sequence_packets);
        return NULL;
    }

    try {
        populate_features(state, output, a_stream, a_stream_type);
    } catch (const std::exception& error) {
        MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES,
            "Feature computation failed on thread %d (%u samples): %s",
            thread_seq, state->sequence_packets, error.what());
        cJSON_Delete(output);
        return NULL;
    }
    return output;
}

// ============================================================================
// 插件入口函数
// ============================================================================

int TI_FEATURES_INIT(void)
{
    MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_INFO, TI_FEATURES,
        "TI_FEATURES_INIT started");

    if (feat_config_read((char*)"./ticonf/ti_features.conf") != 0) {
        MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_FATAL, TI_FEATURES,
            "TI_FEATURES_INIT failed: config read error");
        return -1;
    }

    MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_INFO, TI_FEATURES,
        "TI_FEATURES_INIT completed successfully");
    return 0;
}

void TI_FEATURES_DESTROY(void)
{
    MESA_handle_runtime_log(g_feat_config.log_handle, RLOG_LV_INFO, TI_FEATURES,
        "TI_FEATURES_DESTROY called");
    feat_config_destroy();
}

UCHAR TI_FEATURES_TCP_ENTRY(struct streaminfo *a_stream, void **pme, int thread_seq, void *a_packet)
{
    return traffic_process(a_stream, pme, thread_seq, a_packet, TCP);
}

UCHAR TI_FEATURES_UDP_ENTRY(struct streaminfo *a_stream, void **pme, int thread_seq, void *a_packet)
{
    return traffic_process(a_stream, pme, thread_seq, a_packet, UDP);
}

UCHAR TI_FEATURES_SSL_ENTRY(stSessionInfo *session_info, void **pme, int thread_seq,
                            struct streaminfo *a_stream, void *a_packet)
{
    (void)pme;
    (void)thread_seq;
    (void)a_packet;

    if (!session_info || !a_stream) {
        return PROT_STATE_GIVEME;
    }

    ssl_stream* a_ssl_stream = (ssl_stream*)session_info->app_info;
    char* sni = NULL;
    int len = 0;

    switch(session_info->prot_flag)
    {
    case SSL_CLIENT_HELLO:
        // 提取 SNI 并放入 bridge
        if (sni_bridge_enabled() &&
            a_ssl_stream && a_ssl_stream->stClientHello &&
            strlen((const char*)(a_ssl_stream->stClientHello->server_name)) > 0)
        {
            sni = (char*)malloc(sizeof(char)*MAX_DOMAIN_LEN);
            if (sni) {
                memset(sni, 0, sizeof(char)*MAX_DOMAIN_LEN);
                len = (int)MIN(strlen((const char*)(a_ssl_stream->stClientHello->server_name)), (size_t)(MAX_DOMAIN_LEN - 1));
                memcpy(sni, a_ssl_stream->stClientHello->server_name, len);

                if (stream_bridge_async_data_put(a_stream, g_feat_config.sni_bridge_id, sni) < 0) {
                    free(sni);
                }
            }
        }
        break;
    default:
        break;
    }

    return PROT_STATE_GIVEME;
}

UCHAR TI_FEATURES_QUIC_ENTRY(stSessionInfo *session_info, void **pme, int thread_seq, struct streaminfo *a_stream, void *a_packet)
{
    (void)pme;
    (void)thread_seq;
    (void)a_packet;

    if (!session_info || !a_stream) {
        return PROT_STATE_GIVEME;
    }

    struct quic_info *quic_info = (struct quic_info *)session_info->app_info;
    char* sni = NULL;
    int len = 0;

    switch(session_info->prot_flag)
    {
    case QUIC_CLIENT_HELLO:
        // 提取 SNI 并放入 bridge
        if (sni_bridge_enabled() &&
            quic_info && quic_info->client_hello && quic_info->client_hello->sni &&
            strlen(quic_info->client_hello->sni) > 0)
        {
            sni = (char*)malloc(sizeof(char) * MAX_DOMAIN_LEN);
            if (sni) {
                memset(sni, 0, sizeof(char) * MAX_DOMAIN_LEN);
                len = (int)MIN(strlen(quic_info->client_hello->sni), (size_t)(MAX_DOMAIN_LEN - 1));
                memcpy(sni, quic_info->client_hello->sni, len);

                if (stream_bridge_async_data_put(a_stream, g_feat_config.sni_bridge_id, sni) < 0) {
                    free(sni);
                }
            }
        }
        break;
    default:
        break;
    }

    return PROT_STATE_GIVEME;
}

