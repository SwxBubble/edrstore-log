/**
 * @file data_writer_thd.cc
 * @author Zuoru YANG (zryang@cse.cuhk.edu.hk)
 * @brief implement the interfaces of DataWriterThd 
 * @version 0.1
 * @date 2022-07-22
 * 
 * @copyright Copyright (c) 2022
 * 
 */

#include "../../include/server/data_writer_thd.h"

namespace {
    const char kSimilarDeltaBenefitLog[] = "similar-delta-benefit-log";
    const char kSimilarDeltaBenefitHeader[] =
        "client_id, pair_index, target_chunk_id, base_chunk_id, "
        "target_encrypted_chunk_size, base_encrypted_chunk_size, delta_size, "
        "delta_saved_bytes, delta_ratio";
    mutex similar_delta_log_mutex;
    bool similar_delta_header_ready = false;

    string FpToKey(const uint8_t* fp) {
        return string(reinterpret_cast<const char*>(fp), CHUNK_HASH_SIZE);
    }

    bool ShouldWriteHeader(const char* file_name, const char* expected_header) {
        if (!tool::FileExist(file_name)) {
            return true;
        }
        ifstream log_hdl(file_name, ios_base::in);
        string line;
        while (getline(log_hdl, line)) {
            if (line == expected_header) {
                return false;
            }
        }
        return true;
    }
}

/**
 * @brief Construct a new DataWriterThd object
 * 
 * @param fp_2_addr_db fp to chunk addr index
 * @param feature_2_fp_db feature to fp index
 * @param storage_core storage core
 */
DataWriterThd::DataWriterThd(AbsDatabase* fp_2_addr_db,
    AbsDatabase* feature_2_fp_db, StorageCore* storage_core) {
    fp_2_addr_db_ = fp_2_addr_db;
    feature_2_fp_db_ = feature_2_fp_db;
    storage_core_ = storage_core;
    delta_comp_ = new DeltaComp();
    similar_policy_ = new SimilarPolicy();
}

/**
 * @brief Destroy the DataWriterThd object
 * 
 */
DataWriterThd::~DataWriterThd() {
    delete delta_comp_;
    delete similar_policy_;
}

/**
 * @brief the main process
 * 
 * @param cur_client current client var
 */
void DataWriterThd::Run(ClientVar* cur_client) {
    tool::Logging(my_name_.c_str(), "the main thread is running.\n");
    AbsMQ<WrappedChunk_t>* input_MQ = cur_client->_comp_2_writer_mq;

    struct timeval stime;
    struct timeval etime;
    double total_running_time = 0;

    struct timeval proc_stime;
    struct timeval proc_etime;
    double total_proc_time = 0;

    gettimeofday(&stime, NULL);
    // -------- main process --------
    WrappedChunk_t tmp_data;
    while (true) {
        // extract a chunk from the MQ
        if (input_MQ->_done && input_MQ->IsEmpty()) {
            tool::Logging(my_name_.c_str(), "no chunk in the MQ, all jobs are done.\n");
            break;
        }

        if (input_MQ->Pop(tmp_data)) {
            // check the base chunk
            gettimeofday(&proc_stime, NULL);
            switch (tmp_data.info.stat) {
                case CACHE_DELTA_CHUNK: {
                    this->ProcCacheDeltaChunk(&tmp_data, cur_client);
                    break;
                }
                case UNIQUE_CHUNK: {
                    similar_policy_->FindBaseChunk(feature_2_fp_db_,
                        &tmp_data.info);
                    switch (tmp_data.info.stat) {
                        case SIMILAR_CHUNK: {
                            _total_similar_chunk_num++;
                            _total_similar_data_size += tmp_data.info.size;
                            this->ProcSimilarChunk(&tmp_data, cur_client);
                            break;
                        }
                        case NON_SIMILAR_CHUNK: {
                            this->ProcNonSimilarChunk(&tmp_data, cur_client);
                            similar_policy_->UpdateFeatureIndex(
                                feature_2_fp_db_,
                                tmp_data.info.features,
                                tmp_data.info.fp
                            );
                            break;
                        }
                        default: {
                            tool::Logging(my_name_.c_str(),
                                "wrong unique chunk type.\n");
                            exit(EXIT_FAILURE);
                        }
                    }
                    break;
                }
                default: {
                    tool::Logging(my_name_.c_str(),
                        "wrong chunk type after cache.\n");
                    exit(EXIT_FAILURE);
                }
            }

            // update the fp index
            fp_2_addr_db_->InsertBothBuffer((char*)tmp_data.info.fp, CHUNK_HASH_SIZE,
                (char*)&tmp_data.info.addr, sizeof(KeyForChunkHashDB_t));
            
            gettimeofday(&proc_etime, NULL);
            total_proc_time += tool::GetTimeDiff(proc_stime, proc_etime);
        }
    }

    // check the tail container
    if (cur_client->_cur_container.cur_size != 0) {
        storage_core_->SaveContainer(&cur_client->_cur_container);
    }

    gettimeofday(&etime, NULL);
    total_running_time += tool::GetTimeDiff(stime, etime);

    tool::Logging(my_name_.c_str(), "thread exits, total proc time: %lf, "
        "total running time: %lf\n", total_proc_time, total_running_time);

    return ;
}

/**
 * @brief process a similar chunk
 * 
 * @param input_chunk input chunk
 * @param cur_client current client
 */
void DataWriterThd::ProcSimilarChunk(WrappedChunk_t* input_chunk,
    ClientVar* cur_client) {
    uint8_t base_chunk[ENC_MAX_CHUNK_SIZE];
    uint32_t base_chunk_size = 0;
    uint8_t delta_chunk[ENC_MAX_CHUNK_SIZE];
    uint32_t delta_chunk_size = 0;

    base_chunk_size = this->FetchBaseChunk(input_chunk->info.addr.base_fp,
        base_chunk, cur_client);
    uint64_t base_chunk_id = this->FindChunkID(input_chunk->info.addr.base_fp);

    if(base_chunk_size == 0){
        // avoid delta, directly write
        storage_core_->WriteChunk(&input_chunk->info.addr, input_chunk->data,
        input_chunk->info.size, cur_client);
    }

#ifdef EDR_BREAKDOWN
    gettimeofday(&_comp_delta_stime, NULL);
#endif

    delta_chunk_size = delta_comp_->DeltaEncode(base_chunk, base_chunk_size,
        input_chunk->data, input_chunk->info.size, delta_chunk);

    storage_core_->WriteChunk(&input_chunk->info.addr, delta_chunk,
        delta_chunk_size, cur_client);
    input_chunk->info.addr.stat = COMP_DELTA_CHUNK;
    uint64_t target_chunk_id = this->AssignChunkID(input_chunk->info.fp);

    this->LogSimilarDeltaBenefit(cur_client, input_chunk, base_chunk_size,
        delta_chunk_size, target_chunk_id, base_chunk_id);

    // update stat
    _total_delta_size += delta_chunk_size;

#ifdef EDR_BREAKDOWN
    gettimeofday(&_comp_delta_etime, NULL);
    _total_comp_delta_time += tool::GetTimeDiff(_comp_delta_stime,
        _comp_delta_etime);
    _total_comp_delta_data_size += input_chunk->info.size;
#endif

    return ;
}

void DataWriterThd::LogSimilarDeltaBenefit(ClientVar* cur_client,
    WrappedChunk_t* input_chunk, uint32_t base_chunk_size,
    uint32_t delta_chunk_size, uint64_t target_chunk_id,
    uint64_t base_chunk_id) {
    int64_t delta_saved_bytes = static_cast<int64_t>(input_chunk->info.size) -
        static_cast<int64_t>(delta_chunk_size);
    double delta_ratio = 0;
    if (input_chunk->info.size != 0) {
        delta_ratio = static_cast<double>(delta_chunk_size) /
            static_cast<double>(input_chunk->info.size);
    }

    lock_guard<mutex> lck(similar_delta_log_mutex);
    bool write_header = false;
    if (!similar_delta_header_ready) {
        write_header = ShouldWriteHeader(kSimilarDeltaBenefitLog,
            kSimilarDeltaBenefitHeader);
        similar_delta_header_ready = true;
    }
    ofstream log_hdl;
    log_hdl.open(kSimilarDeltaBenefitLog, ios_base::app | ios_base::out);
    if (!log_hdl.is_open()) {
        tool::Logging(my_name_.c_str(),
            "cannot open the similar delta benefit log file.\n");
        exit(EXIT_FAILURE);
    }

    if (write_header) {
        log_hdl << kSimilarDeltaBenefitHeader << endl;
    }
    log_hdl << cur_client->_client_id << ", "
        << _total_similar_chunk_num << ", "
        << target_chunk_id << ", "
        << base_chunk_id << ", "
        << input_chunk->info.size << ", "
        << base_chunk_size << ", "
        << delta_chunk_size << ", "
        << delta_saved_bytes << ", "
        << delta_ratio << endl;
    log_hdl.close();
    return ;
}

uint64_t DataWriterThd::AssignChunkID(uint8_t* fp) {
    lock_guard<mutex> lck(chunk_id_mutex_);
    string fp_key = FpToKey(fp);
    auto iter = chunk_id_idx_.find(fp_key);
    if (iter != chunk_id_idx_.end()) {
        return iter->second;
    }
    uint64_t chunk_id = next_chunk_id_++;
    chunk_id_idx_[fp_key] = chunk_id;
    return chunk_id;
}

uint64_t DataWriterThd::FindChunkID(uint8_t* fp) {
    lock_guard<mutex> lck(chunk_id_mutex_);
    string fp_key = FpToKey(fp);
    auto iter = chunk_id_idx_.find(fp_key);
    if (iter == chunk_id_idx_.end()) {
        return 0;
    }
    return iter->second;
}

/**
 * @brief process a non-similar chunk 
 * 
 * @param input_chunk input chunk
 * @param cur_client current client
 */
void DataWriterThd::ProcNonSimilarChunk(WrappedChunk_t* input_chunk,
    ClientVar* cur_client) {
    storage_core_->WriteChunk(&input_chunk->info.addr, input_chunk->data,
        input_chunk->info.size, cur_client);
    input_chunk->info.addr.stat = COMP_BASE_CHUNK;
    this->AssignChunkID(input_chunk->info.fp);
    return ;
}

/**
 * @brief process a cache delta chunk
 * 
 * @param input_chunk input chunk
 * @param cur_client current client
 */
void DataWriterThd::ProcCacheDeltaChunk(WrappedChunk_t* input_chunk,
    ClientVar* cur_client) {
    storage_core_->WriteChunk(&input_chunk->info.addr, input_chunk->data,
        input_chunk->info.size, cur_client);
    input_chunk->info.addr.stat = CACHE_DELTA_CHUNK;
    return ;
}

/**
 * @brief fetch the base chunk
 * 
 * @param base_fp base chunk fp
 * @param base_data base chunk data
 * @param cur_client current client
 * @return uint32_t base chunk size
 */
uint32_t DataWriterThd::FetchBaseChunk(uint8_t* base_fp, uint8_t* base_data,
    ClientVar* cur_client) {
    string base_addr_str;

    // step-1: query the fp index to get the base chunk address
    if (!fp_2_addr_db_->QueryBuffer((char*)base_fp, CHUNK_HASH_SIZE, base_addr_str)) {
        tool::Logging(my_name_.c_str(), "req base chunk not exits.\n");
        exit(EXIT_FAILURE);
    }

    // step-2: read base chunk from the disk
    KeyForChunkHashDB_t* base_addr = (KeyForChunkHashDB_t*)&base_addr_str[0];
    bool read = storage_core_->ReadChunk(base_addr, base_data, cur_client);
    
    if(read == false){
        return 0;
    }

    return base_addr->len;
}
