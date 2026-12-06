// Port of tsc/internal/compiler/projectreferenceparser.go.

#include <unordered_set>

#include "compiler/loader.hpp"

namespace tspp::compiler {

void ProjectReferenceParseTask::parse(FileLoader& loader) {
  resolved = loader.host.getResolvedProjectReference(configName, loader.toPath(configName.asPath()));
  if (resolved == nullptr) {
    return;
  }
  resolved->parseInputOutputNames();
  if (const std::vector<tspath::RootedFilePath>& subReferences = resolved->resolvedProjectReferencePaths();
      !subReferences.empty()) {
    for (const tspath::RootedFilePath& subReference : subReferences) {
      auto subTask = std::make_shared<ProjectReferenceParseTask>();
      subTask->configName = subReference;
      subTasks.push_back(std::move(subTask));
    }
  }
}

namespace {

std::vector<std::shared_ptr<ProjectReferenceParseTask>> createProjectReferenceParseTasks(
    std::span<const tspath::RootedFilePath> projectReferences) {
  std::vector<std::shared_ptr<ProjectReferenceParseTask>> result;
  for (const tspath::RootedFilePath& configName : projectReferences) {
    auto task = std::make_shared<ProjectReferenceParseTask>();
    task->configName = configName;
    result.push_back(std::move(task));
  }
  return result;
}

class ProjectReferenceParser {
 public:
  ProjectReferenceParser(FileLoader& loader, bool singleThreaded) : loader_(loader), wg_(singleThreaded) {}
  // Circular references make the tasks own each other through subTasks; break the cycles so they are freed.
  ~ProjectReferenceParser() {
    for (const tspath::PathKey& path : tasksByFileName_.keys()) {
      if (std::optional<std::shared_ptr<ProjectReferenceParseTask>> task = tasksByFileName_.load(path)) {
        (*task)->subTasks.clear();
      }
    }
  }

  void parse(std::vector<std::shared_ptr<ProjectReferenceParseTask>>& tasks) {
    start(tasks);
    wg_.runAndWait();
    initMapper(tasks);
  }

 private:
  void start(std::vector<std::shared_ptr<ProjectReferenceParseTask>>& tasks) {
    for (std::shared_ptr<ProjectReferenceParseTask>& task : tasks) {
      tspath::PathKey path = loader_.toPath(task->configName.asPath());
      auto [loadedTask, loaded] = tasksByFileName_.loadOrStore(path, task);
      if (loaded) {
        // dedup tasks to ensure correct file order, regardless of which task would be started first
        task = loadedTask;
      } else {
        wg_.queue([this, task] {
          task->parse(loader_);
          start(task->subTasks);
        });
      }
    }
  }

  void initMapper(std::vector<std::shared_ptr<ProjectReferenceParseTask>>& tasks) {
    ProjectReferenceFileMapper& mapper = *loader_.projectReferences.mapper;
    std::unordered_set<ProjectReferenceParseTask*> seen;
    mapper.referencesInConfigFile[mapper.rootConfigPath()] = initMapperWorker(tasks, seen);
    // Go resolutionHost: the faking host only applies with useSourceOfProjectReference, which tspp does not support.
  }

  std::vector<tspath::PathKey> initMapperWorker(std::vector<std::shared_ptr<ProjectReferenceParseTask>>& tasks,
                                                std::unordered_set<ProjectReferenceParseTask*>& seen) {
    std::vector<tspath::PathKey> results;
    if (tasks.empty()) {
      return results;
    }
    ProjectReferenceFileMapper& mapper = *loader_.projectReferences.mapper;
    for (const std::shared_ptr<ProjectReferenceParseTask>& task : tasks) {
      tspath::PathKey path = loader_.toPath(task->configName.asPath());
      results.push_back(path);
      // ensure we only walk each task once
      if (!seen.insert(task.get()).second) {
        continue;
      }
      mapper.configToProjectReference[path] = task->resolved;
      if (task->resolved != nullptr && mapper.config->configFile != task->resolved->configFile) {
        // Map current task's files first, before recursing into subtasks.
        // This matches TypeScript's behavior where child project references
        // overwrite parent entries when a file belongs to multiple projects.
        for (const auto& [key, value] : task->resolved->sourceToProjectReference()) {
          mapper.sourceToProjectReference[key] = value;
        }
        for (const auto& [key, value] : task->resolved->outputDtsToProjectReference()) {
          mapper.outputDtsToProjectReference[key] = value;
        }
      }
      std::vector<tspath::PathKey> referencesInConfig = initMapperWorker(task->subTasks, seen);
      mapper.referencesInConfigFile[path] = std::move(referencesInConfig);
    }
    return results;
  }

  FileLoader& loader_;
  core::WorkGroup wg_;
  collections::SyncMap<tspath::PathKey, std::shared_ptr<ProjectReferenceParseTask>> tasksByFileName_;
};

}  // namespace

void parseProjectReferences(FileLoader& loader, bool singleThreaded,
                            std::span<const tspath::RootedFilePath> projectReferences) {
  ProjectReferenceParser parser(loader, singleThreaded);
  std::vector<std::shared_ptr<ProjectReferenceParseTask>> rootTasks =
      createProjectReferenceParseTasks(projectReferences);
  parser.parse(rootTasks);
}

}  // namespace tspp::compiler
