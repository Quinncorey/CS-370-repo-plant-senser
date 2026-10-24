# this is my test to fallow thar star no matter how hopeless no matter how far

## 2026-10-24: Quinn's session: store mq doorbell (needs Larry's review)
- plant-store now sends one 8 B pm_mq_summary after every successful plog_append.
- Quinn's ruling: any mq_send failure, EAGAIN included, exits the store with 2 (supervisor
  restart). The records are already in the log; the analyzer catches up from its own cursor.
- proto.h (Larry's): only PM_MQ_NAME changed, to "/Plant_Queue_1".
- Left for Larry: the MQ comment in proto.h still says EAGAIN "drops the doorbell and
  counts it". That no longer matches the store. Also note: until the analyzer drains the
  queue, the store exits 2 after 8 appends (crash loop under the supervisor).
