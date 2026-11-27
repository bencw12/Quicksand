#include <numa.h>
#include <sched.h>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <iostream>

extern "C" {
#include <base/assert.h>
}

#include "nu/command_line.hpp"

namespace {

inline unsigned int get_num_cores_of_current_numa() {
  unsigned int numa_node;

  BUG_ON(getcpu(nullptr, &numa_node) != 0);
  auto bitmask = numa_allocate_cpumask();
  BUG_ON(!bitmask);
  BUG_ON(numa_node_to_cpus(numa_node, bitmask) != 0);
  auto num_cores_of_current_numa = numa_bitmask_weight(bitmask);
  numa_bitmask_free(bitmask);
  return num_cores_of_current_numa;
}

}  // namespace

namespace nu {

const auto kDescDefaultLen =
    boost::program_options::options_description::m_default_line_length;

OptionsDesc::OptionsDesc(std::string desc_str, bool help)
    : desc(desc_str, kDescDefaultLen * 2, kDescDefaultLen) {
  if (help) {
    desc.add_options()("help,h", "print help");
  }
}

void check_either_constraint(const boost::program_options::variables_map &vm,
                             const std::string &opt1, const std::string &opt2) {
  if (vm.count(opt1) && !vm[opt1].defaulted() && vm.count(opt2) &&
      !vm[opt2].defaulted()) {
    throw std::logic_error(std::string("Both '") + opt1 + "' and '" + opt2 +
                           "' are specified.");
  }
  if (!vm.count(opt1) && !vm[opt1].defaulted() && !vm.count(opt2) &&
      !vm[opt2].defaulted()) {
    throw std::logic_error(std::string("Neither '") + opt1 + "' nor '" + opt2 +
                           "' is specified.");
  }
}

void OptionsDesc::parse(int argc, char **argv) {
  try {
    boost::program_options::store(parse_command_line(argc, argv, desc), vm);
    boost::program_options::notify(vm);
    if (vm.count("help")) {
      std::cout << desc << std::endl;
      exit(0);
    }
    for (auto &c : either_constraints) {
      check_either_constraint(vm, c.first, c.second);
    }
  } catch (std::exception &e) {
    std::cout << desc << std::endl;
    std::cerr << e.what() << std::endl;
    exit(-EINVAL);
  }
}

void OptionsDesc::add_either_constraint(std::string opt1, std::string opt2) {
  either_constraints.emplace_back(opt1, opt2);
}

NuOptionsDesc::NuOptionsDesc(bool help) : OptionsDesc("Nu arguments", help) {
  desc.add_options()("main,m", "execute the main function")(
      "controller,t",
      boost::program_options::value(&ctrl_ip_str)->default_value("18.18.1.1"),
      "controller ip")("lpid,l",
                       boost::program_options::value(&lpid)->required(),
                       "logical process id (receive a free id if passing 0)")(
      "nomemps", "don't react to memory pressure")(
      "nocpups", "don't react to CPU pressure")(
      "isol", "as an isolated node (which also implies nomemps and nocpups")(
      "dump,d", "print the configuration file to screen");
}

CaladanOptionsDesc::CaladanOptionsDesc(int default_guaranteed,
                                       int default_spinning,
                                       std::optional<std::string> default_ip,
                                       bool help)
    : OptionsDesc("Caladan arguments", help) {
  auto max_num_kthreads = get_num_cores_of_current_numa() - 2;
  auto ip_opt =
      default_ip
          ? boost::program_options::value(&ip)->default_value(*default_ip)
          : boost::program_options::value(&ip);
  desc.add_options()("conf,f", boost::program_options::value(&conf_path),
                     "caladan configuration file")(
      "kthreads,k",
      boost::program_options::value(&kthreads)->default_value(max_num_kthreads),
      "number of kthreads (if conf unspecified)")(
      "guaranteed,g",
      boost::program_options::value(&guaranteed)
          ->default_value(default_guaranteed),
      "number of guaranteed kthreads (if conf unspecified)")(
      "spinning,p",
      boost::program_options::value(&spinning)->default_value(default_spinning),
      "number of spinning kthreads (if conf unspecified)")(
      "ip,i", ip_opt, "IP address (if conf unspecified)")(
      "netmask,n",
      boost::program_options::value(&netmask)->default_value("255.255.255.0"),
      "netmask (if conf unspecified)")(
      "gateway,w",
      boost::program_options::value(&gateway)->default_value("18.18.1.1"),
      "gateway address (if conf unspecified)");
  add_either_constraint("conf", "kthreads");
  add_either_constraint("conf", "guaranteed");
  add_either_constraint("conf", "spinning");
  add_either_constraint("conf", "ip");
  add_either_constraint("conf", "netmask");
  add_either_constraint("conf", "gateway");
}

void write_options_to_file(std::string path, const AllOptionsDesc &desc) {
  write_options_to_file(path, desc.caladan);

  {
    std::ofstream ofs(path, std::ios_base::app);
    if (!desc.vm.count("nomemps") && !desc.vm.count("isol")) {
      ofs << "runtime_react_mem_pressure 1" << std::endl;
    }
    if (!desc.vm.count("nocpups") && !desc.vm.count("isol")) {
      ofs << "runtime_react_cpu_pressure 1" << std::endl;
    }
  }

  if (desc.vm.count("dump")) {
    std::cout << "----------caladan conf file----------" << std::endl;
    std::ifstream ifs(path);
    std::cout << ifs.rdbuf() << std::endl;
  }
}

void write_options_to_file(std::string path, const CaladanOptionsDesc &desc) {
  // NU_MTU overrides the 9000-byte default: every runtime that exchanges
  // messages must use an MTU the NIC ports between them actually carry.
  const char *mtu_env = getenv("NU_MTU");
  const auto kMTU = mtu_env ? atoi(mtu_env) : 9000;
  constexpr auto kQDelayUs = 10;
  constexpr auto kLogLevel = 0;
  // NU_PRIORITY=lc makes this runtime latency-critical for the IOKernel
  // (it preempts best-effort runtimes); the default stays best-effort.
  const char *priority = getenv("NU_PRIORITY");
  const std::string kPriority = priority ? priority : "be";

  std::ofstream ofs(path);
  ofs << "host_addr " << desc.ip << std::endl;
  ofs << "host_netmask " << desc.netmask << std::endl;
  ofs << "host_gateway " << desc.gateway << std::endl;
  ofs << "host_mtu " << kMTU << std::endl;
  ofs << "runtime_kthreads " << desc.kthreads << std::endl;
  ofs << "runtime_guaranteed_kthreads " << desc.guaranteed << std::endl;
  ofs << "runtime_spinning_kthreads " << desc.spinning << std::endl;
  ofs << "runtime_priority " << kPriority << std::endl;
  ofs << "runtime_qdelay_us " << kQDelayUs << std::endl;
  ofs << "enable_directpath 1" << std::endl;
  // Several runtimes on one machine cannot resolve each other with ARP (a
  // broadcast sent on the port is not delivered back to it). NU_LOCAL_PEERS
  // lists the IPs of all runtimes sharing the machine, comma separated; each
  // then takes a MAC derived from its IP and gets static ARP entries for the
  // others.
  if (auto *peers = getenv("NU_LOCAL_PEERS")) {
    auto mac_of = [](const std::string &ip) {
      unsigned a = 0, b = 0, c = 0, d = 0;
      sscanf(ip.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d);
      char buf[32];
      snprintf(buf, sizeof(buf), "02:00:%02x:%02x:%02x:%02x", a, b, c, d);
      return std::string(buf);
    };
    ofs << "host_mac " << mac_of(desc.ip) << std::endl;
    std::stringstream ss(peers);
    std::string ip;
    while (std::getline(ss, ip, ',')) {
      if (!ip.empty() && ip != desc.ip) {
        ofs << "static_arp " << ip << " " << mac_of(ip) << std::endl;
      }
    }
  }
  ofs << "log_level " << kLogLevel << std::endl;
}

AllOptionsDesc::AllOptionsDesc()
    : OptionsDesc("Usage: nu_args caladan_args [--] [app_args]", true),
      nu(false),
      caladan(0, 0, std::nullopt, false) {
  desc.add(nu.desc).add(caladan.desc);
  either_constraints.insert(either_constraints.end(),
                            nu.either_constraints.begin(),
                            nu.either_constraints.end());
  either_constraints.insert(either_constraints.end(),
                            caladan.either_constraints.begin(),
                            caladan.either_constraints.end());
}

}  // namespace nu
