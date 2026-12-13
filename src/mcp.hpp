#pragma once
#include "audit.hpp"
#include <iostream>
#include <sstream>

// The client cannot choose a URL, executable, file path or scan arguments.
inline int serve_audit(const Options& options) {
    Json::StreamWriterBuilder writer;
    writer["indentation"]="";
    Json::CharReaderBuilder reader;
    reader["rejectDupKeys"]=true;
    reader["failIfExtra"]=true;
    reader["stackLimit"]=64;
    bool initialized=false,ready=false;
    string last;
    Value previous=options.baseline_path.empty()?Value():read_json(utf8_path(options.baseline_path));
    for (string line;std::getline(std::cin,line);) {
        Value request,response;
        response["jsonrpc"]="2.0";
        response["id"]=Value();
        auto error=[&](int code,const string& message){
            response.removeMember("result");
            response["error"]["code"]=code;
            response["error"]["message"]=message;
        };
        try {
            std::istringstream input(line);
            string reason;
            if (line.size()>1048576 || !Json::parseFromStream(reader,input,&request,&reason))
                error(-32700,"Invalid JSON");
            else if (!request.isObject() || request["jsonrpc"]!="2.0" || !request["method"].isString())
                error(-32600,"Invalid request");
            else {
                const auto method=request["method"].asString();
                if (!request.isMember("id")) {
                    if (method=="notifications/initialized" && initialized) ready=true;
                    continue;
                }
                response["id"]=request["id"];
                auto& result=response["result"];
                if (method=="initialize") {
                    result["protocolVersion"]="2025-06-18";
                    result["serverInfo"]["name"]="site-audit";
                    result["serverInfo"]["version"]="0.4.1";
                    result["capabilities"]["tools"]=Value(Json::objectValue);
                    initialized=true;
                } else if (method=="ping") result=Value(Json::objectValue);
                else if (!ready) error(-32002,"Initialize first");
                else if (method=="tools/list") {
                    for (auto name:{"audit_site","last_report"}) {
                        Value tool;
                        tool["name"]=name;
                        tool["description"]=string(name)=="audit_site"?
                            "Visit the configured site with fixed audit settings. Compare with the last complete scan.":
                            "Read the last audit summary without sending requests.";
                        auto& schema=tool["inputSchema"];
                        schema["type"]="object";schema["properties"]=Value(Json::objectValue);
                        schema["additionalProperties"]=false;
                        result["tools"].append(tool);
                    }
                } else if (method=="tools/call") {
                    const auto& params=request["params"];
                    if (!params.isObject() || (params["name"]!="audit_site" && params["name"]!="last_report") ||
                        (params.isMember("arguments") && (!params["arguments"].isObject() || !params["arguments"].empty())))
                        error(-32602,"Expected a listed tool without arguments");
                    else {
                        if (params["name"]=="audit_site") {
                            auto report=run_audit(options);
                            if (!options.deployment.empty()) report.diagnostics["deployment"]=options.deployment;
                            if (!previous.isNull()) report.compare(previous);
                            last=agent_findings(report);
                            if (!previous.isNull())
                                last+="\nVerified fixes: "+std::to_string(report.baseline["fixed"].size())+
                                      "\nUnverified: "+std::to_string(report.baseline["unverified"].size());
                            if (report.complete) previous=report.json();
                            else last+="\nPartial coverage. Previous baseline retained.";
                            if (!options.json_path.empty()) write_json_atomic(utf8_path(options.json_path),report.json());
                        }
                        auto& block=result["content"][0];
                        block["type"]="text";
                        block["text"]=last.empty()?"No scan yet.":last;
                    }
                } else error(-32601,"Unknown method");
            }
        } catch (const std::exception&) { error(-32603,"Audit or message processing failed"); }
        std::cout<<Json::writeString(writer,response)<<'\n'<<std::flush;
        if (!std::cout) return 2;
    }
    return 0;
}
