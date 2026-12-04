#ifndef DGS_LOGGER_H
#define DGS_LOGGER_H

#include "include/dgs/thread_pool.h"
#include "include/dgs/types.h"

#include <chrono>
#include <fstream>



namespace DGS
{
    class Logger
    {
        public:
            // THE ORDER OF THESE TWO MEMBERS MATTERS: members are destroyed in REVERSE declaration order. With
            // `file` first, the pool is destroyed earlier and drains while the stream is still alive. The
            // initialiser list follows the same order (construction follows DECLARATION order).
            // See docs/history/2026-09-03-logger-member-order.md
            Logger(const std::string& filename) : file(filename, std::ios::app), pool(1)
            {
                if (file.tellp() == 0)
                    file << "timestamp,type,entityType,uuid,fd,bytes,ram,performance\n";
            }
            
            void log(LogEntry e)
            {
                pool.enqueue([this, e]()
                {
                   file <<  e.time_stamp << "," << (int)e.type << "," << (int)e.entityType << "," << e.uuid << "," << e.fd << "," << e.bytes << ","  << e.ramUsage << "," << e.performance << "\n";
                });
            }
        private:
            std::ofstream file;   // FIRST: destroyed LAST, once the pool has drained
            ThreadPool    pool;   // SECOND: destroyed first, flushing its queue into a live `file`
    };
};

#endif