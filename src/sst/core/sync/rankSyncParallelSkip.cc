// Copyright 2009-2026 NTESS. Under the terms
// of Contract DE-NA0003525 with NTESS, the U.S.
// Government retains certain rights in this software.
//
// Copyright (c) 2009-2026, NTESS
// All rights reserved.
//
// This file is part of the SST software package. For license
// information, see the LICENSE file in the top level directory of the
// distribution.

#include "sst_config.h"

#include "sst/core/sync/rankSyncParallelSkip.h"

#include "sst/core/event.h"
#include "sst/core/exit.h"
#include "sst/core/link.h"
#include "sst/core/profile.h"
#include "sst/core/profile/syncProfileTool.h"
#include "sst/core/serialization/serializer.h"
#include "sst/core/simulation.h"
#include "sst/core/sst_mpi.h"
#include "sst/core/sync/syncQueue.h"
#include "sst/core/timeConverter.h"

#include <cstddef>

#if SST_EVENT_PROFILING
#define SST_EVENT_PROFILE_START auto event_profile_start = std::chrono::high_resolution_clock::now();

#define SST_EVENT_PROFILE_STOP                                                                                  \
    auto event_profile_stop = std::chrono::high_resolution_clock::now();                                        \
    auto event_profile_count =                                                                                  \
        std::chrono::duration_cast<std::chrono::nanoseconds>(event_profile_stop - event_profile_start).count(); \
    sim->incrementSerialCounters(event_profile_count);
#else
#define SST_EVENT_PROFILE_START
#define SST_EVENT_PROFILE_STOP
#endif

namespace SST {

// Static Data Members
SimTime_t RankSyncParallelSkip::myNextSyncTime = 0;

///// RankSyncParallelSkip class /////

RankSyncParallelSkip::RankSyncParallelSkip(RankInfo num_ranks) :
    RankSync(num_ranks),
    mpiWaitTime(0.0),
    deserializeTime(0.0),
    send_count(0),
    serializeReadyBarrier(num_ranks.thread),
    slaveExchangeDoneBarrier(num_ranks.thread),
    allDoneBarrier(num_ranks.thread)
{
    max_period     = Simulation::getSimulation()->getMinPartTC().getFactor();
    myNextSyncTime = max_period;
    recv_count     = new int[num_ranks_.thread];
    for ( uint32_t i = 0; i < num_ranks_.thread; i++ ) {
        recv_count[i] = 0;
    }
    link_send_queue = new SST::Core::ThreadSafe::UnboundedQueue<comm_recv_pair*>[num_ranks_.thread];
}

RankSyncParallelSkip::~RankSyncParallelSkip()
{
    for ( auto i = comm_send_map.begin(); i != comm_send_map.end(); ++i ) {
        delete i->second.squeue;
    }
    comm_send_map.clear();

    comm_recv_map.clear();

    delete[] recv_count;
    delete[] link_send_queue;

    if ( mpiWaitTime > 0.0 || deserializeTime > 0.0 )
        Output::getDefaultObject().verbose(CALL_INFO, 1, 0,
            "RankSyncParallelSkip mpiWait: %lg sec  deserializeWait:  %lg sec\n", mpiWaitTime, deserializeTime);
}

ActivityQueue*
RankSyncParallelSkip::registerLink(const RankInfo& to_rank, const RankInfo& from_rank, Link* link)
{
    std::scoped_lock slock(lock);

    // For sends, we track the remote rank and thread ID
    RankSyncQueue* queue;
    if ( comm_send_map.count(to_rank) == 0 ) {
        send_count++;
        comm_send_map[to_rank].to_rank = to_rank;
        queue = comm_send_map[to_rank].squeue = new RankSyncQueue(to_rank);
        comm_send_map[to_rank].remote_size    = RankSyncRecvBuffer::initialSize();
        comm_send_map[to_rank].squeue->setProfileTools(profile_tools_);
    }
    else {
        queue = comm_send_map[to_rank].squeue;
    }

    // For recv's, we track the remote rank and the local thread.
    // Need to create a RankInfo object with this data to use in the
    // map.
    RankInfo remote_rank_local_thread(to_rank.rank, from_rank.thread);
    if ( comm_recv_map.count(remote_rank_local_thread) == 0 ) {
        recv_count[from_rank.thread]++;
        comm_recv_map[remote_rank_local_thread].remote_rank  = to_rank.rank;
        comm_recv_map[remote_rank_local_thread].local_thread = from_rank.thread;
    }

    link_maps[to_rank.rank].emplace_back(link->getId(), reinterpret_cast<uintptr_t>(link));
#ifdef __SST_DEBUG_EVENT_TRACKING__
    link->setSendingComponentInfo("SYNC", "SYNC", "");
#endif
    return queue;
}

void
RankSyncParallelSkip::setRestartTime(SimTime_t time)
{
    if ( Simulation::getSimulation()->getRank().thread == 0 ) {
        myNextSyncTime = time;
    }
}

void
RankSyncParallelSkip::finalizeLinkConfigurations()
{
    // Set the size of the BoundedQueue that is the work queue for
    // serializations
    deserialize_queue.initialize(comm_recv_map.size());
    serialize_queue.initialize(comm_send_map.size());
    send_queue.initialize(comm_send_map.size());
}

void
RankSyncParallelSkip::prepareForComplete()
{}

void
RankSyncParallelSkip::setSignals(int end, int usr, int alrm)
{
    sig_end_  = end;
    sig_usr_  = usr;
    sig_alrm_ = alrm;
}

bool
RankSyncParallelSkip::getSignals(int& end, int& usr, int& alrm)
{
    end  = sig_end_;
    usr  = sig_usr_;
    alrm = sig_alrm_;
    return sig_end_ || sig_usr_ || sig_alrm_;
}

void
RankSyncParallelSkip::setShutdownFlags(bool enter_shutdown, Simulation::ShutdownMode_t shutdown_mode)
{
    // This must be atomic because it can be set from any thread
    if ( enter_shutdown ) {
        enter_shutdown_.store(enter_shutdown);
        shutdown_mode_.store(static_cast<unsigned>(shutdown_mode));
    }
}

void
RankSyncParallelSkip::setCkptFlag(bool generate_ckpt)
{
    if ( generate_ckpt ) generate_ckpt_.store(true);
}

void
RankSyncParallelSkip::setFlags(bool enter_interactive, bool enter_shutdown, Simulation::ShutdownMode_t shutdown_mode)
{
    if ( enter_interactive ) enter_interactive_.store(enter_interactive);

    setShutdownFlags(enter_shutdown, shutdown_mode);
}

void
RankSyncParallelSkip::getShutdownFlags(bool& enter_shutdown, Simulation::ShutdownMode_t& shutdown_mode)
{
    enter_shutdown = enter_shutdown_.load();
    switch ( shutdown_mode_ ) {
    case 0:
        shutdown_mode = Simulation::ShutdownMode_t::SHUTDOWN_CLEAN;
        break;
    case 1:
        shutdown_mode = Simulation::ShutdownMode_t::SHUTDOWN_SIGNAL;
        break;
    case 2:
        shutdown_mode = Simulation::ShutdownMode_t::SHUTDOWN_EMERGENCY;
        break;
    }
}

void
RankSyncParallelSkip::getCkptFlag(bool& generate_ckpt)
{
    generate_ckpt = generate_ckpt_.load();
}

void
RankSyncParallelSkip::getFlags(bool& enter_interactive, bool& enter_shutdown, Simulation::ShutdownMode_t& shutdown_mode)
{

    enter_interactive = enter_interactive_.load();
    getShutdownFlags(enter_shutdown, shutdown_mode);
}

void
RankSyncParallelSkip::clearFlags()
{
    enter_interactive_.store(false);
    enter_shutdown_.store(false);
    shutdown_mode_.store(0);
    generate_ckpt_.store(false);
}

uint64_t
RankSyncParallelSkip::getDataSize() const
{
    size_t count = 0;
    for ( auto it = comm_send_map.begin(); it != comm_send_map.end(); ++it ) {
        count += it->second.squeue->getDataSize();
    }

    for ( auto it = comm_recv_map.begin(); it != comm_recv_map.end(); ++it ) {
        count += it->second.rbuf.getDataSize();
    }
    return count;
}

void
RankSyncParallelSkip::execute(int thread)
{
    if ( thread == 0 ) {
        exchange_master(thread);
        allDoneBarrier.wait(); /* Sync up with slave finish below */
    }
    else {
        serializeReadyBarrier.wait(); /* Wait for exchange_master() to start up */
        exchange_slave(thread);       /* Waits at the end */
        allDoneBarrier.wait();        /* Wait for exchange_master to finish */
    }
}

void
RankSyncParallelSkip::exchange_slave(int thread)
{

    // Check the serialize_queue for work.
    comm_send_pair* ser;

    Simulation* sim = Simulation::getSimulation();

    while ( serialize_queue.try_remove(ser) ) {
        // Measures serialization time
        SST_EVENT_PROFILE_START

        // Serialize the events
        ser->squeue->getData();

        SST_EVENT_PROFILE_STOP

        // Send back to master to do MPI send
        send_queue.try_insert(ser);
    }

    // After serialization is done, start processing the receives.

    int my_recv_count = recv_count[thread];

    // Do nothing until there are events to be sent on this thread's
    // links
    SimTime_t current_cycle = sim->getCurrentSimCycle();

    // Two things left to do.  Deserialize receives and send
    // deserialized events on the proper link.  Will preferentially
    // send first.
    comm_recv_pair* recv;
    while ( my_recv_count != 0 || remaining_deser.load() != 0 ) {
        // Check to see if there are sends to be done.
        if ( link_send_queue[thread].try_remove(recv) ) {

            // comm_recv_pair* recv = link_send_queue[thread].remove();
            my_recv_count--;

            for ( size_t i = 0; i < recv->activity_vec.size(); i++ ) {
                Event*    ev    = static_cast<Event*>(recv->activity_vec[i]);
                SimTime_t delay = ev->getDeliveryTime() - current_cycle;
                getDeliveryLink(ev)->send(delay, ev);
            }
            recv->activity_vec.clear();
        }
        else if ( deserialize_queue.try_remove(recv) ) {
            remaining_deser--;
            deserializeMessage(recv);
            link_send_queue[recv->local_thread].insert(recv);
        }
    }
    slaveExchangeDoneBarrier.wait();
}

void
RankSyncParallelSkip::exchange_master(int UNUSED(thread))
{
#ifdef SST_CONFIG_HAVE_MPI

    // Each send uses one request per chunk, plus one if the remote buffer has to grow
    std::vector<MPI_Request> sreqs;
    // First thing to do is fill the serialize_queue.
    for ( auto i = comm_send_map.begin(); i != comm_send_map.end(); ++i ) {
        serialize_queue.try_insert(&(i->second));
    }

    remaining_deser = comm_recv_map.size();

    serializeReadyBarrier.wait(); /* Wait for / release slaves to serialize */

    for ( auto i = comm_recv_map.begin(); i != comm_recv_map.end(); ++i ) {
        // Post all the receives for the first messages
        int tag                  = 2 * i->second.local_thread;
        i->second.first_received = false;
        i->second.recv_done      = false;
        i->second.rbuf.postFirstRecv(i->second.remote_rank, tag, &i->second.req);
    }

    // Do all the sends, but if there are no sends to do, then help
    // with serialization
    int             my_send_count = send_count;
    comm_send_pair* send;

#if SST_EVENT_PROFILING
    Simulation* sim = Simulation::getSimulation();
#endif

    while ( my_send_count != 0 ) {
        if ( send_queue.try_remove(send) ) {
            my_send_count--;

            int tag = 2 * send->to_rank.thread;
            send->squeue->sendData(send->to_rank.rank /*dest*/, tag, tag + 1, send->remote_size, sreqs);
        }
        else if ( serialize_queue.try_remove(send) ) {
            // Serialize the events
            SST_EVENT_PROFILE_START
            send->squeue->getData();
            SST_EVENT_PROFILE_STOP

            // Send back to master to do MPI send
            send_queue.try_insert(send);
        }
        else {
            sst_pause();
        }
    }

    // Do all the receives as they arrive. The remaining messages of each transfer are received without blocking, so
    // that the transfers from different ranks overlap, and each transfer is handed off to be deserialized as soon as
    // all of its messages have arrived.
    int receives_to_process = comm_recv_map.size();
    while ( receives_to_process != 0 ) {
        for ( auto i = comm_recv_map.begin(); i != comm_recv_map.end(); ++i ) {
            comm_recv_pair& recv = i->second;
            if ( recv.recv_done ) continue;

            int flag;
            if ( !recv.first_received ) {
                MPI_Test(&recv.req, &flag, MPI_STATUS_IGNORE);
                if ( !flag ) continue;

                // The first message has arrived, so post the receives for any remaining messages
                recv.first_received = true;
                recv.rest_reqs.clear();
                recv.rbuf.postRemainingRecvs(recv.remote_rank, 2 * recv.local_thread + 1, recv.rest_reqs);
            }

            // This is immediately true if there are no remaining messages
            MPI_Testall(recv.rest_reqs.size(), recv.rest_reqs.data(), &flag, MPI_STATUSES_IGNORE);
            if ( !flag ) continue;

            recv.recv_done = true;
            receives_to_process--;
            deserialize_queue.try_insert(&recv);
        }
    }

    // For now simply call exchange_slave() to deliver events
    exchange_slave(0); /* Barriers at end */

    // Clear the RankSyncQueues used to send the data after all the sends have completed
    // waitStart = SST::Core::Profile::now();
    MPI_Waitall(sreqs.size(), sreqs.data(), MPI_STATUSES_IGNORE);
    // mpiWaitTime += SST::Core::Profile::getElapsed(waitStart);

    for ( auto i = comm_send_map.begin(); i != comm_send_map.end(); ++i ) {
        i->second.squeue->clear();
    }

    // Check to see when the next event is scheduled, then do an
    // all_reduce with min operator and set next sync time to be
    // min + max_period.

    // Need to get the local minimum, then do a global minimum
    // SimTime_t input = Simulation::getSimulation()->getNextActivityTime();
    SimTime_t input = Simulation::getLocalMinimumNextActivityTime();
    SimTime_t min_time;
    MPI_Allreduce(&input, &min_time, 1, MPI_UINT64_T, MPI_MIN, MPI_COMM_WORLD);

    myNextSyncTime = min_time + max_period;

    /* Exchange signals */
    int32_t local_signals[3]  = { sig_end_, sig_usr_, sig_alrm_ };
    int32_t global_signals[3] = { 0, 0, 0 };
    MPI_Allreduce(&local_signals, &global_signals, 3, MPI_INT32_T, MPI_MAX, MPI_COMM_WORLD);

    sig_end_  = global_signals[0];
    sig_usr_  = global_signals[1];
    sig_alrm_ = global_signals[2];

    int32_t local_flags[4]  = { static_cast<int32_t>(enter_interactive_), static_cast<int32_t>(enter_shutdown_),
         static_cast<int32_t>(shutdown_mode_), static_cast<int32_t>(generate_ckpt_) };
    int32_t global_flags[4] = { 0, 0, 0, 0 };
    MPI_Allreduce(&local_flags, &global_flags, 4, MPI_INT32_T, MPI_MAX, MPI_COMM_WORLD);

    enter_interactive_ = global_flags[0];
    enter_shutdown_    = global_flags[1];
    shutdown_mode_     = global_flags[2];
    generate_ckpt_     = global_flags[3];

#endif
}

void
RankSyncParallelSkip::exchangeLinkUntimedData(int UNUSED_WO_MPI(thread), std::atomic<int>& UNUSED_WO_MPI(msg_count))
{
#ifdef SST_CONFIG_HAVE_MPI
    if ( thread != 0 ) {
        return;
    }
    exchangeOnThread0(true);

    // Do an allreduce to see if there were any messages sent
    int input = msg_count;

    int count;
    MPI_Allreduce(&input, &count, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
    msg_count = count;
#endif
}

void
RankSyncParallelSkip::exchangeSetupData(int UNUSED_WO_MPI(thread))
{
#ifdef SST_CONFIG_HAVE_MPI
    if ( thread != 0 ) return;

    // Deliver the events sent during setup(), then free the buffers, which may have grown large during init() and
    // setup(). Every rank does this at the same time, so the senders' and receivers' buffer sizes stay consistent.
    exchangeOnThread0(false);
    releaseBuffers();
#endif
}

void
RankSyncParallelSkip::releaseBuffers()
{
    for ( auto i = comm_send_map.begin(); i != comm_send_map.end(); ++i ) {
        i->second.squeue->releaseBuffer();
        i->second.remote_size = RankSyncRecvBuffer::initialSize();
    }
    for ( auto i = comm_recv_map.begin(); i != comm_recv_map.end(); ++i ) {
        i->second.rbuf.reset();
    }
}

#ifdef SST_CONFIG_HAVE_MPI
void
RankSyncParallelSkip::exchangeOnThread0(bool untimed)
{
    SimTime_t current_cycle = Simulation::getSimulation()->getCurrentSimCycle();

    // Each send uses one request per chunk, plus one if the remote buffer has to grow
    std::vector<MPI_Request>               sreqs;
    std::vector<MPI_Request>               rreqs(comm_recv_map.size());
    std::vector<comm_recv_map_t::iterator> rpairs(comm_recv_map.size());
    int                                    rreq_count = 0;

    for ( auto i = comm_recv_map.begin(); i != comm_recv_map.end(); ++i ) {
        // Post all the receives for the first messages
        int tag            = 2 * i->second.local_thread;
        rpairs[rreq_count] = i;
        i->second.rbuf.postFirstRecv(i->second.remote_rank, tag, &rreqs[rreq_count++]);
    }

    for ( auto i = comm_send_map.begin(); i != comm_send_map.end(); ++i ) {

        // Do all the sends
        // Serialize the data in the syncQueue
        i->second.squeue->getData();

        int tag = 2 * i->second.to_rank.thread;
        i->second.squeue->sendData(i->second.to_rank.rank /*dest*/, tag, tag + 1, i->second.remote_size, sreqs);
    }

    // As each first message arrives, post the receives for the remaining messages from that rank, so that they can
    // arrive while waiting for the other first messages. Then wait for all of the remaining messages.
    std::vector<MPI_Request> rest_reqs;
    for ( int n = 0; n < rreq_count; ++n ) {
        int index = MPI_UNDEFINED;
        MPI_Waitany(rreq_count, rreqs.data(), &index, MPI_STATUS_IGNORE);
        auto& recv = rpairs[index]->second;
        recv.rbuf.postRemainingRecvs(recv.remote_rank, 2 * recv.local_thread + 1, rest_reqs);
    }
    MPI_Waitall(rest_reqs.size(), rest_reqs.data(), MPI_STATUSES_IGNORE);

    for ( auto i = comm_recv_map.begin(); i != comm_recv_map.end(); ++i ) {

        // Deserialize all the events
        std::vector<Activity*> activities;
        i->second.rbuf.unpack(activities);

        for ( unsigned int j = 0; j < activities.size(); j++ ) {
            Event* ev = static_cast<Event*>(activities[j]);
            if ( untimed )
                sendUntimedData_sync(getDeliveryLink(ev), ev);
            else
                getDeliveryLink(ev)->send(ev->getDeliveryTime() - current_cycle, ev);
        }
    }

    // Clear the RankSyncQueues used to send the data after all the sends have completed
    MPI_Waitall(sreqs.size(), sreqs.data(), MPI_STATUSES_IGNORE);

    for ( auto i = comm_send_map.begin(); i != comm_send_map.end(); ++i ) {
        i->second.squeue->clear();
    }
}
#endif

void
RankSyncParallelSkip::deserializeMessage(comm_recv_pair* msg)
{
    auto deserialStart = SST::Core::Profile::now();

    msg->rbuf.unpack(msg->activity_vec);

    deserializeTime += SST::Core::Profile::getElapsed(deserialStart);
}

void
RankSyncParallelSkip::setProfileToolList(Profile::SyncProfileToolList* profile_tools)
{
    profile_tools_ = profile_tools;
}

int                   RankSyncParallelSkip::sig_end_(0);
int                   RankSyncParallelSkip::sig_usr_(0);
int                   RankSyncParallelSkip::sig_alrm_(0);
std::atomic<bool>     RankSyncParallelSkip::enter_interactive_(false);
std::atomic<bool>     RankSyncParallelSkip::enter_shutdown_(false);
std::atomic<unsigned> RankSyncParallelSkip::shutdown_mode_(0);
std::atomic<bool>     RankSyncParallelSkip::generate_ckpt_(false);

} // namespace SST
