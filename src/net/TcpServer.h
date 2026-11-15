#ifndef STREAMSIGHT_NET_TCPSERVER_H
#define STREAMSIGHT_NET_TCPSERVER_H

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "Socket.h"
#include "TcpConnection.h"

namespace streamsight::net {

class Acceptor;
class EventLoop;

class TcpServer {
 public:
  TcpServer(EventLoop* event_loop);
  virtual ~TcpServer();

  virtual bool Start(std::string ip, uint16_t port);
  virtual void Stop();

  std::string GetIPAddress() const { return ip_; }

  uint16_t GetPort() const { return port_; }

  // Point-in-time copy of all live connections (reaper iteration).
  std::vector<TcpConnection::Ptr> SnapshotConnections();

 protected:
  virtual TcpConnection::Ptr OnConnect(SOCKET sockfd);
  virtual void AddConnection(SOCKET sockfd, TcpConnection::Ptr tcp_conn);
  virtual void RemoveConnection(SOCKET sockfd);

  EventLoop* event_loop_;
  uint16_t port_;
  std::string ip_;
  std::unique_ptr<Acceptor> acceptor_;
  bool is_started_;
  std::mutex mutex_;
  std::condition_variable stop_cv_;
  std::unordered_map<SOCKET, TcpConnection::Ptr> connections_;
};

}  // namespace streamsight::net

#endif
