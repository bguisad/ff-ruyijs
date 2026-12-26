// HTMLImageElement image fetch (ARCHITECTURE.md, image fetch). A src change
// starts the fetch through the asynchronous port and returns; the outcome runs
// later at a task boundary and fires the element's trusted load or error, as
// Firefox's LoadBlockingAsyncEventDispatcher does. While in flight the fetch
// delays the load event of the element's node document when that is this
// realm's main document (nsImageLoadingContent's ImageLoadTask BlockOnload).
// Retiring the document cancels its fetches and loads no new ones.
#include "document_model/state.h"
#include "document_model/model_hyperlink.h"
#include "browser_environment/environment.h"
#include "runtime/runtime.h"
#include "interaction/realm.h"
#include "jsfriendapi.h"
#include "js/Object.h"
#include "js/Realm.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include "js/RootingAPI.h"

namespace ruyijs::document_model {
void ImageSourceChanged(State&, NodeKey);
// One in-flight fetch: the element (rooted until the outcome) and the
// generation it was started for. `owner` is cleared when the realm's State goes.
struct ImageRequest {
  State* owner;
  JS::PersistentRootedObject image;
  uint32_t generation;
  bool blocking;
  ImageRequest(State* state, JSObject* element, uint32_t current, bool blocks)
      : owner(state), image(state->cx, element), generation(current), blocking(blocks) {}
};
namespace {
const JSClass kImageTaskClass = {"Image source task", JSCLASS_HAS_RESERVED_SLOTS(2)};
bool RunImageSourceTask(JSContext* cx, unsigned argc, JS::Value* vp) {
  auto args = JS::CallArgsFromVp(argc, vp);
  auto* state = static_cast<State*>(js::GetFunctionNativeReserved(&args.callee(), 0).toPrivate());
  if (!state) { args.rval().setUndefined(); return true; }
  // An image stays listed until the batch is done: ReclaimPending keeps the
  // node of a listed image, and one script never held has nothing else.
  for (size_t i = 0; i < state->pendingImages.size() && !JS_IsExceptionPending(cx); ++i) {
    const NodeKey key = state->pendingImages[i].key;
    ImageSourceChanged(*state, key);
  }
  state->pendingImages.clear();
  if (JS_IsExceptionPending(cx)) return false;
  args.rval().setUndefined();
  return true;
}
// Whether `key` is an HTMLImageElement, and the document it belongs to.
bool ReadImage(const State& state, NodeKey key, NodeKey* document) {
  NodeSnapshot node;
  if (state.model.Inspect(key, &node, Model::kInspectNames).code != ErrorCode::None ||
      std::strcmp(node.interface_name, "HTMLImageElement") != 0)
    return false;
  *document = node.owner_document;
  return true;
}
// Lists one image; the first of a batch posts the task that runs them all.
void ListImage(State& state, NodeKey key) {
  Wrapper* existing = state.Find(key);
  for (auto& pending : state.pendingImages) {
    if (Same(pending.key, key)) {
      if (!pending.image && existing && existing->object) {
        pending.image = std::make_unique<JS::PersistentRootedObject>(state.cx, existing->object);
      }
      return;
    }
  }
  PendingImage item;
  item.key = key;
  if (existing && existing->object) {
    item.image = std::make_unique<JS::PersistentRootedObject>(state.cx, existing->object);
  }
  state.pendingImages.push_back(std::move(item));
  if (state.pendingImages.size() != 1) return;
  JSContext* cx = state.cx;
  // The task belongs to this document's realm, whichever realm's setter or
  // appendChild got here: it is dropped with the document and never runs on a
  // freed State.
  JSAutoRealm realm(cx, state.page);
  JS::RootedFunction fn(cx, js::NewFunctionWithReserved(cx, RunImageSourceTask, 0, 0,
                                                        "Image source task"));
  if (!fn) {
    JS_ClearPendingException(cx);
    state.pendingImages.clear();
    return;
  }
  JS::RootedObject callback(cx, JS_GetFunctionObject(fn));
  js::SetFunctionNativeReserved(callback, 0, JS::PrivateValue(&state));
  if (!state.environment.PostTask(callback)) {
    JS_ClearPendingException(cx);
    state.pendingImages.clear();
  }
}
// The outcome, on the owning thread at a task boundary.
void ImageLoaded(void* raw, const ImageLoadOutcome& outcome) {
  std::unique_ptr<ImageRequest> request(static_cast<ImageRequest*>(raw));
  State* state = request->owner;
  if (!state) return;
  auto& pending = state->imageRequests;
  pending.erase(std::remove(pending.begin(), pending.end(), request.get()), pending.end());
  if (request->blocking && state->imageLoadBlockers) --state->imageLoadBlockers;
  // A document whose ports were cleared (navigated away, frame removed) fires nothing.
  if (!state->imageLoad) return;
  JSContext* cx = state->cx;
  JS::RootedObject image(cx, request->image);
  auto* entry = static_cast<Wrapper*>(JS::GetReservedSlot(image, 0).toPrivate());
  if (!entry || entry->dead || entry->imageGeneration != request->generation) return;
  if (outcome.loaded) {
    entry->imageNaturalWidth = outcome.width;
    entry->imageNaturalHeight = outcome.height;
    entry->imageMime = outcome.mime;
    entry->imageBytes = outcome.bytes;
  } else {
    entry->imageMime.clear();
    entry->imageBytes.clear();
  }
  entry->imageComplete = true;
  JSAutoRealm realm(cx, image);
  (void)entry->owner->interaction.Fire(image, outcome.loaded ? "load" : "error", false, false);
}
}
// A src change. A document without a browsing context (template content,
// DOMParser, createHTMLDocument) loads no images.
void QueueImageSource(State& state, NodeKey key) {
  NodeKey document;
  if (ReadImage(state, key, &document) && Same(document, state.main)) ListImage(state, key);
}
// Adopted images, as Firefox's HTMLImageElement::NodeInfoChanged: a document
// that loads images loads the source again, whatever became of it before -
// `template.content.cloneNode(true)` with a src set on the copy starts here.
// Any other document queues nothing, and a task still queued from the old
// document fails there (ImageSourceChanged).
void AdoptImageSources(State& state, State& source,
                       const std::vector<std::pair<NodeKey, NodeKey>>& pairs) {
  for (const auto& [from, to] : pairs) {
    bool queued = false;
    for (auto it = source.pendingImages.begin(); it != source.pendingImages.end(); ++it) {
      if (!Same(it->key, from)) continue;
      source.pendingImages.erase(it);
      queued = true;
      break;
    }
    NodeKey document;
    std::optional<DomString> src;
    if (!ReadImage(state, to, &document)) continue;
    if (!queued && (!Same(document, state.main) ||
                    state.model.GetAttribute(to, u"src", &src).code != ErrorCode::None || !src))
      continue;
    ListImage(state, to);
  }
}
void OrphanImageRequests(State& state, bool settle) {
  for (ImageRequest* request : state.imageRequests) {
    // A retired document's fetch is cancelled: the element is complete
    // (broken) and fires nothing, as Firefox does for a removed frame.
    if (settle && request->image) {
      auto* entry = static_cast<Wrapper*>(JS::GetReservedSlot(request->image, 0).toPrivate());
      if (entry && !entry->dead && entry->imageGeneration == request->generation)
        entry->imageComplete = true;
    }
    request->owner = nullptr;
    request->image.reset();
  }
  state.imageRequests.clear();
  state.pendingImages.clear();
  state.imageLoadBlockers = 0;
}
void ImageSourceChanged(State& state, NodeKey key) {
  NodeKey owner;
  if (!ReadImage(state, key, &owner)) return;
  // Queued by this document and since adopted by one that loads no images:
  // the load fails without a fetch (nsImageLoadingContent::LoadImage).
  const bool active = Same(owner, state.main);
  JSContext* cx = state.cx;
  JSAutoRealm realm(cx, state.page);
  JS::RootedValue element(cx);
  // Null: the node was released (WrapLocal).
  if (!state.Wrap(key, &element) || !element.isObject()) return;
  JS::RootedObject object(cx, &element.toObject());
  Wrapper* entry = state.Find(object);
  if (!entry) return;
  ++entry->imageGeneration;
  entry->imageComplete = false;
  entry->imageNaturalWidth = 0;
  entry->imageNaturalHeight = 0;
  entry->imageMime.clear();
  entry->imageBytes.clear();
  std::optional<DomString> src;
  if (state.model.GetAttribute(key, u"src", &src).code != ErrorCode::None) {
    entry->imageComplete = true;
    return;
  }
  if (!src) { entry->imageComplete = true; return; }
  std::string href, referer;
  DocumentSnapshot document;
  JS::RootedValue base(cx), source(cx);
  // Firefox does not resolve src="" against the document. The original async
  // port delivers this empty-URL failure as a later error event without a fetch.
  if (active && !src->empty() &&
      state.model.InspectDocument(owner, &document).code == ErrorCode::None &&
      (document.url ? Value(cx, DomStringView(*document.url), &base) : state.environment.URL(&base)) &&
      Value(cx, DomStringView(*src), &source)) {
    JS::RootedString baseString(cx, base.toString()), sourceString(cx, source.toString());
    std::string raw;
    if (!ToUTF8(cx, baseString, &referer) || !ToUTF8(cx, sourceString, &raw) ||
        ReadHyperlink(raw, referer, HyperlinkField::Href, &href).code != ErrorCode::None)
      href.clear();
  }
  if (JS_IsExceptionPending(cx)) { entry->imageComplete = true; return; }
  // An inactive (retired) document loads no image and fires nothing.
  if (!state.imageLoad) { entry->imageComplete = true; return; }
  auto* request = new ImageRequest(&state, object, entry->imageGeneration, active);
  state.imageRequests.push_back(request);
  if (active) ++state.imageLoadBlockers;
  state.imageLoad(state.imageLoadContext, href, referer, &ImageLoaded, request);
}
}
