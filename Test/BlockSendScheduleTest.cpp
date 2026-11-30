#include "../Network/BlockSendSchedule.h"
#include <iostream>

using namespace std::chrono_literals;
void Require(bool value,const char* message) { if(!value)throw std::runtime_error(message); }
int main() {
    try {
        const chain::BlockSendSchedule::Clock::time_point zero{};
        chain::BlockSendSchedule schedule(200,12);
        schedule.Observe(0,zero,1);
        Require(schedule.Deadline()==zero+188ms&&!schedule.Due(zero+187ms),"Initial block send time is wrong");
        schedule.Observe(201,zero+201ms,1);
        Require(schedule.Due(zero+201ms)&&schedule.Deadline()==zero+188ms,"Busy work discarded an overdue send time");
        schedule.Advance(201,zero+201ms);
        Require(schedule.Deadline()==zero+388ms,"Unproduced current slot lost its send time");
        schedule.Advance(201,zero+201ms,true);
        Require(schedule.Deadline()==zero+588ms,"A produced slot was scheduled for a second block");
        schedule.Observe(210,zero+210ms,2);
        Require(schedule.Deadline()==zero+388ms,"A new head did not permit the current slot's send");
        schedule.Observe(100,zero+250ms,2);
        Require(schedule.Deadline()==zero+388ms,"Clock correction extended a scheduled send");
        schedule.Observe(401,zero+401ms,3);
        Require(schedule.Due(zero+401ms)&&schedule.Deadline()==zero+388ms,"Adopting a parent discarded an overdue send");
        chain::BlockSendSchedule shortest(1,1);shortest.Observe(0,zero,1);
        Require(shortest.Due(zero),"Minimum slot length is not supported");
        std::cout<<"Absolute block send deadlines, overdue work and clock corrections passed\n";return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
