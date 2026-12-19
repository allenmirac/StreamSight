
#ifndef STREAMSIGHT_NET_CHANNEL_H
#define STREAMSIGHT_NET_CHANNEL_H

#include <functional>
#include <memory>

#if defined(__linux) || defined(__linux__)
#include <sys/epoll.h>
#endif

#include "Socket.h"

namespace streamsight::net {

enum EventType {
  EVENT_NONE = 0,
#if defined(__linux) || defined(__linux__)
  EVENT_IN = EPOLLIN,
  EVENT_PRI = EPOLLPRI,
  EVENT_OUT = EPOLLOUT,
  EVENT_ERR = EPOLLERR,
  EVENT_HUP = EPOLLHUP,
  EVENT_RDHUP = EPOLLRDHUP
#else
  EVENT_IN = 1,
  EVENT_PRI = 2,
  EVENT_OUT = 4,
  EVENT_ERR = 8,
  EVENT_HUP = 16,
  EVENT_RDHUP = 8192
#endif
};

class Channel {
 public:
  typedef std::function<void()> EventCallback;

  Channel() = delete;

  Channel(SOCKET sockfd) : sockfd_(sockfd) {}

  virtual ~Channel(){};

  void SetReadCallback(const EventCallback& cb) { read_callback_ = cb; }

  void SetWriteCallback(const EventCallback& cb) { write_callback_ = cb; }

  void SetCloseCallback(const EventCallback& cb) { close_callback_ = cb; }

  void SetErrorCallback(const EventCallback& cb) { error_callback_ = cb; }

  SOCKET GetSocket() const { return sockfd_; }

  int GetEvents() const { return events_; }
  void SetEvents(int events) { events_ = events; }

  void EnableReading() { events_ |= EVENT_IN; }

  void EnableWriting() { events_ |= EVENT_OUT; }

  void DisableReading() { events_ &= ~EVENT_IN; }

  void DisableWriting() { events_ &= ~EVENT_OUT; }

  bool IsNoneEvent() const { return events_ == EVENT_NONE; }
  bool IsWriting() const { return (events_ & EVENT_OUT) != 0; }
  bool IsReading() const { return (events_ & EVENT_IN) != 0; }

  void Tie(const std::shared_ptr<void>& owner) {
    tie_ = owner;
    tied_ = true;
  }

  void HandleEvent(int events) {
    std::shared_ptr<void> guard;
    if(tied_) {
      guard = tie_.lock();
      if(!guard) return;
    }
    HandleEventGuard(events);
  }

 private:
  void HandleEventGuard(int events) {
    if ((events & EVENT_HUP) && !(events & EVENT_IN)) {
      if(close_callback_) {
        close_callback_();
        return;
      }
    }

    if (events & (EVENT_ERR)) {
      if(error_callback_) {
        error_callback_();
      }
    }
    
    if (events & (EVENT_PRI | EVENT_IN | EVENT_RDHUP)) {
      if(read_callback_) {
        read_callback_();
      }
    }

    if (events & EVENT_OUT) {
      if(write_callback_) {
        write_callback_();
      }
    }
  }
  
  EventCallback read_callback_ = [] {};
  EventCallback write_callback_ = [] {};
  EventCallback close_callback_ = [] {};
  EventCallback error_callback_ = [] {};

  SOCKET sockfd_ = 0;
  int events_ = 0;

  std::weak_ptr<void> tie_;
  bool tied_ = false;
};

typedef std::shared_ptr<Channel> ChannelPtr;

}  // namespace streamsight::net

#endif
